# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Dependency-free tests: unittest discover -s telemetry/tests from documentdb-local."""

from concurrent.futures import ThreadPoolExecutor
import csv
import json
from pathlib import Path
import sys
import threading
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from aggregation import (  # noqa: E402
    Aggregator, AUTHENTICATION_METRIC, ERROR_BUCKETS, FRESHNESS_S,
    MAX_BATCH_POINTS, MAX_COUNT, MAX_RECENT_BATCHES, OPERATIONS,
    OPERATIONS_METRIC, REPLAY_TTL_S, ERROR_CODES, ERROR_NAMES, ERROR_TYPES, UNKNOWN_ERROR,
)


class Clocks:
    def __init__(self):
        self.monotonic = 1000.0
        self.wall = 1_800_000_000.0

    def clock(self):
        return self.monotonic

    def wall_clock(self):
        return self.wall


class AggregationTests(unittest.TestCase):
    def setUp(self):
        self.clocks = Clocks()
        self.aggregator = Aggregator(self.clocks.clock, self.clocks.wall_clock)

    def point(self, **overrides):
        end = int(self.clocks.wall * 1_000_000_000)
        point = dict(metric=OPERATIONS_METRIC, operation="Find", error_type=None,
                     outcome=None, value=1, start_ns=end - 1_000_000_000, end_ns=end)
        point.update(overrides)
        return point

    def assert_invariants(self, summaries):
        errors = [summary for summary in summaries if summary["event"] == "documentdb_local_error_summary"]
        operations = [summary for summary in summaries if summary["event"] == "documentdb_local_operation_summary"]
        self.assertEqual(sum(int(summary["error_count"]) for summary in errors),
                         sum(int(summary["failed_count"]) for summary in operations))
        for summary in summaries:
            self.assertTrue(all(isinstance(value, str) for value in summary.values()))
            self.assertEqual(summary["schema_version"], "otel_v2")
            self.assertGreaterEqual(int(summary["window_duration_s"]), 0)
            if summary["event"] == "documentdb_local_error_summary":
                self.assertIn(summary["error_type"], ERROR_TYPES)
                self.assertGreater(int(summary["error_count"]), 0)
            if summary["event"] != "documentdb_local_operation_summary":
                continue
            failed = int(summary["failed_count"])
            self.assertLessEqual(failed, int(summary["completed_count"]))
            self.assertEqual(failed, sum(int(summary["error_" + bucket + "_count"])
                                         for bucket in ERROR_BUCKETS))

    def test_success_and_failure_are_disjoint_completions(self):
        points = [self.point(value=5), self.point(value=2, error_type="DuplicateKey"),
                  self.point(value=3, error_type="ExceededTimeLimit"),
                  self.point(error_type="", outcome="failure")]
        self.assertEqual(self.aggregator.ingest(iter(points)),
                         dict(accepted=4, rejected=0, duplicate=0))
        summaries = self.aggregator.drain()
        self.assert_invariants(summaries)
        summary = summaries[0]
        self.assertEqual(summary["completed_count"], "11")
        self.assertEqual(summary["failed_count"], "5")
        self.assertEqual(summary["error_duplicate_key_count"], "2")
        self.assertEqual(summary["error_timeout_count"], "3")
        self.assertEqual(self.aggregator.drain(), [])

    def test_explicit_error_mapping_and_no_exception_heuristics(self):
        cases = {
            "AuthenticationFailed": "authentication", "18": "authentication",
            "Unauthorized": "authorization", "13": "authorization",
            "BadValue": "invalid_request", "2": "invalid_request",
            "FailedToParse": "invalid_request", "9": "invalid_request",
            "TypeMismatch": "invalid_request", "14": "invalid_request",
            "InvalidLength": "invalid_request", "16": "invalid_request",
            "InvalidOptions": "invalid_request", "72": "invalid_request",
            "InvalidNamespace": "invalid_request", "73": "invalid_request",
            "DocumentFailedValidation": "invalid_request", "121": "invalid_request",
            "BsonObjectTooLarge": "invalid_request", "10334": "invalid_request",
            "DuplicateKey": "duplicate_key", "11000": "duplicate_key",
            "ExceededTimeLimit": "timeout", "50": "timeout",
            "LockTimeout": "timeout", "24": "timeout",
            "CommandNotFound": "unsupported", "59": "unsupported",
            "CommandNotSupported": "unsupported", "115": "unsupported",
            "CommandNotSupportedOnView": "unsupported", "166": "unsupported",
            "OptionNotSupportedOnView": "unsupported", "167": "unsupported",
            "QueryFeatureNotAllowed": "unsupported", "224": "unsupported",
            "OperationNotSupportedInTransaction": "unsupported", "263": "unsupported",
            "InternalError": "internal", "1": "internal",
            "PoolTimeout": "other", "auth": "other", "AuthenticationException": "other",
            "11001": "other", "DuplicateKey secret": "other", " ": "other",
        }
        for error, bucket in cases.items():
            with self.subTest(error=error):
                aggregator = Aggregator(self.clocks.clock, self.clocks.wall_clock)
                aggregator.ingest([self.point(operation="SaslStart", error_type=error)])
                summaries = aggregator.drain()
                self.assert_invariants(summaries)
                summary = summaries[0]
                self.assertEqual(summary["operation"], "auth")
                self.assertEqual(summary["error_" + bucket + "_count"], "1")

    def test_operation_display_and_command_spelling(self):
        cases = {"Find": "find", "Aggregate": "aggregate", "Insert": "insert",
                 "Update": "update", "Delete": "delete", "GetMore": "get_more",
                 "getMore": "get_more", "get_more": "get_more", "SaslStart": "auth",
                 "SaslContinue": "auth", "Authenticate": "auth", "Ping": "admin",
                 "Hello": "admin", "CreateIndexes": "admin", "secret.operation": "other"}
        for operation, family in cases.items():
            with self.subTest(operation=operation):
                aggregator = Aggregator(self.clocks.clock, self.clocks.wall_clock)
                aggregator.ingest([self.point(operation=operation)])
                self.assertEqual(aggregator.drain()[0]["operation"], family)

    def test_authentication_outcomes_do_not_create_operation_errors(self):
        points = [self.point(metric=AUTHENTICATION_METRIC, outcome="success", value=7),
                  self.point(metric=AUTHENTICATION_METRIC, outcome="failure", value=3,
                             error_type="PoolTimeout"),
                  self.point(operation="SaslContinue", error_type="ExceededTimeLimit"),
                  self.point(operation="SaslStart", error_type="InternalError")]
        self.aggregator.ingest(points)
        summaries = self.aggregator.drain()
        self.assert_invariants(summaries)
        operation, authentication = summaries[:2]
        self.assertEqual(operation["completed_count"], "2")
        self.assertEqual(operation["error_authentication_count"], "0")
        self.assertEqual(operation["error_timeout_count"], "1")
        self.assertEqual(operation["error_internal_count"], "1")
        self.assertEqual(authentication["event"], "documentdb_local_authentication_summary")
        self.assertEqual(authentication["success_count"], "7")
        self.assertEqual(authentication["failed_count"], "3")
        self.assertNotIn("operation", authentication)

    def test_same_timestamp_namespace_series_sum_before_dedup(self):
        batch = [self.point(value=2, namespace="secret.one"),
                 self.point(value=2, namespace="secret.two")]
        self.assertEqual(self.aggregator.ingest(batch)["accepted"], 2)
        self.assertEqual(self.aggregator.drain()[0]["completed_count"], "4")
        self.assertEqual(self.aggregator.ingest([self.point(value=4)]),
                         dict(accepted=0, rejected=0, duplicate=1))
        self.assertEqual(self.aggregator.drain(), [])

    def test_batch_order_partition_and_aliases_do_not_change_digest(self):
        batch = [self.point(value=2, error_type="11000"), self.point(value=3)]
        self.aggregator.ingest(batch)
        before = repr(self.aggregator._operations), list(self.aggregator._recent.items())
        replay = [self.point(operation="find", value=1), self.point(value=2),
                  self.point(error_type="DuplicateKey", value=2)]
        self.assertEqual(self.aggregator.ingest(replay)["duplicate"], 3)
        self.assertEqual(before, (repr(self.aggregator._operations),
                                  list(self.aggregator._recent.items())))
        self.assertEqual(self.aggregator.ingest(list(reversed(batch)))["duplicate"], 2)

    def test_different_interval_is_not_a_replay(self):
        point = self.point()
        self.aggregator.ingest([point])
        point["start_ns"] += 1
        point["end_ns"] += 1
        self.assertEqual(self.aggregator.ingest([point])["accepted"], 1)
        self.assertEqual(self.aggregator.drain()[0]["completed_count"], "2")

    def test_invalid_values_and_types(self):
        for value in (True, False, 0, -1, MAX_COUNT + 1, 1.0, "1", None, [], {}):
            with self.subTest(value=value):
                self.assertEqual(self.aggregator.ingest([self.point(value=value)]),
                                 dict(accepted=0, rejected=1, duplicate=0))
        for overrides in ({"operation": []}, {"error_type": 18}, {"metric": []},
                          {"outcome": []}, {"metric": "unknown.secret"},
                          {"outcome": "unknown.secret"}):
            self.assertEqual(self.aggregator.ingest([self.point(**overrides)])["rejected"], 1)
        self.assertEqual(self.aggregator.ingest([None, {}, []])["rejected"], 3)
        self.assertEqual(self.aggregator.drain(), [])

    def test_unknown_or_missing_authentication_outcomes_rejected(self):
        for outcome in (None, "", "explicit_failure", "typed_error", "SUCCESS", "secret"):
            self.assertEqual(self.aggregator.ingest([
                self.point(metric=AUTHENTICATION_METRIC, outcome=outcome)
            ])["rejected"], 1)
        self.assertEqual(self.aggregator.drain(), [])

    def test_timestamp_validation_and_freshness_boundaries(self):
        now = int(self.clocks.wall * 1_000_000_000)
        invalid = [{"start_ns": 0}, {"start_ns": -1}, {"end_ns": 0},
                   {"start_ns": True}, {"end_ns": float(now)},
                   {"start_ns": now + 1},
                   {"start_ns": now - FRESHNESS_S * 1_000_000_000 - 1},
                   {"end_ns": now + 60 * 1_000_000_000 + 1},
                   {"start_ns": 1, "end_ns": now - 301 * 1_000_000_000}]
        for overrides in invalid:
            with self.subTest(overrides=overrides):
                self.assertEqual(self.aggregator.ingest([self.point(**overrides)])["rejected"], 1)
        self.assertEqual(self.aggregator.ingest([
            self.point(start_ns=now - 300 * 1_000_000_000),
            self.point(start_ns=now, end_ns=now + 60 * 1_000_000_000),
        ])["accepted"], 2)

    def test_privacy_in_output_and_persistent_state(self):
        secret = "credential-canary-private-db-query"
        point = self.point(operation=secret, error_type=secret,
                           resource={secret: secret}, namespace=secret)
        self.aggregator.ingest([point])
        self.assertNotIn(secret, repr(vars(self.aggregator)))
        summaries = self.aggregator.drain()
        self.assert_invariants(summaries)
        summary = summaries[0]
        self.assertEqual(summaries[1]["error_type"], UNKNOWN_ERROR)
        self.assertNotIn(secret, json.dumps(summary))
        self.assertEqual(summary["operation"], "other")
        self.assertEqual(summary["error_other_count"], "1")
        point.clear()
        self.assertEqual(summary["completed_count"], "1")

    def test_snapshots_are_detached_and_duration_uses_monotonic_clock(self):
        self.aggregator.ingest([self.point()])
        self.clocks.monotonic += 12.9
        self.clocks.wall -= 600
        summary, = self.aggregator.drain()
        self.assertEqual(summary["window_duration_s"], "12")
        self.assertEqual(int(summary["window_start"]) % 60, 0)
        summary["completed_count"] = "999"
        self.aggregator.ingest([self.point(value=2)])
        self.clocks.monotonic -= 100
        later, = self.aggregator.drain()
        self.assertEqual(later["completed_count"], "2")
        self.assertEqual(later["window_duration_s"], "0")

    def test_overflow_rejects_whole_batch_without_breaking_invariants(self):
        self.aggregator.ingest([self.point(value=MAX_COUNT - 1)])
        batch = [self.point(value=2, error_type="InternalError"),
                 self.point(operation="Insert")]
        self.assertEqual(self.aggregator.ingest(batch), dict(accepted=0, rejected=2, duplicate=0))
        summaries = self.aggregator.drain()
        self.assertEqual(len(summaries), 1)
        self.assertEqual(summaries[0]["completed_count"], str(MAX_COUNT - 1))
        self.assert_invariants(summaries)
        self.assertEqual(self.aggregator.ingest(batch)["accepted"], 2)
        self.assertEqual(self.aggregator.ingest([self.point(value=MAX_COUNT)] * 2)["rejected"], 2)

    def test_authentication_overflow_is_also_atomic(self):
        self.aggregator.ingest([self.point(metric=AUTHENTICATION_METRIC,
                                          outcome="failure", value=MAX_COUNT)])
        self.assertEqual(self.aggregator.ingest([
            self.point(metric=AUTHENTICATION_METRIC, outcome="success"), self.point()
        ])["rejected"], 2)
        summary, = self.aggregator.drain()
        self.assertEqual(summary["failed_count"], str(MAX_COUNT))
        self.assertEqual(summary["success_count"], "0")

    def test_replay_cache_capacity_and_ttl(self):
        original = self.point()
        self.aggregator.ingest([original])
        for index in range(1, MAX_RECENT_BATCHES + 1):
            self.aggregator.ingest([self.point(end_ns=original["end_ns"] + index)])
        self.assertEqual(len(self.aggregator._recent), MAX_RECENT_BATCHES)
        self.assertTrue(all(isinstance(key, bytes) and len(key) == 32
                            for key in self.aggregator._recent))
        self.assertEqual(self.aggregator.ingest([original])["accepted"], 1)
        self.clocks.monotonic += REPLAY_TTL_S
        self.assertEqual(self.aggregator.ingest([original])["accepted"], 1)
        self.assertEqual(len(self.aggregator._recent), 1)

    def test_batch_bound_and_fixed_counter_families(self):
        point = self.point()
        result = self.aggregator.ingest(point.copy() for _ in range(MAX_BATCH_POINTS + 2))
        self.assertEqual(result, dict(accepted=MAX_BATCH_POINTS, rejected=2, duplicate=0))
        self.assertEqual(set(self.aggregator._operations), set(OPERATIONS))
        self.assertTrue(all(len(values) == 9 for values in self.aggregator._operations.values()))
        self.assertEqual(self.aggregator.drain()[0]["completed_count"], str(MAX_BATCH_POINTS))

    def test_concurrent_replays_commit_once(self):
        point = self.point(value=3, error_type="Unauthorized")
        with ThreadPoolExecutor(max_workers=8) as executor:
            results = list(executor.map(lambda _: self.aggregator.ingest([point]), range(50)))
        self.assertEqual(sum(result["accepted"] for result in results), 1)
        self.assertEqual(sum(result["duplicate"] for result in results), 49)
        summaries = self.aggregator.drain()
        self.assertEqual(summaries[0]["completed_count"], "3")
        self.assert_invariants(summaries)

    def test_concurrent_ingestion_and_drain_conserve_counts(self):
        start = threading.Barrier(5)
        collected = []
        collected_lock = threading.Lock()

        def producer(worker):
            start.wait()
            for index in range(150):
                point = self.point(value=2, end_ns=self.point()["end_ns"] + worker * 150 + index,
                                   error_type="DuplicateKey" if index % 2 else None)
                self.assertEqual(self.aggregator.ingest([point])["accepted"], 1)

        def drainer():
            start.wait()
            for _ in range(200):
                summaries = self.aggregator.drain()
                with collected_lock:
                    collected.extend(summaries)

        with ThreadPoolExecutor(max_workers=5) as executor:
            futures = [executor.submit(producer, worker) for worker in range(4)]
            futures.append(executor.submit(drainer))
            for future in futures:
                future.result()
        collected.extend(self.aggregator.drain())
        self.assert_invariants(collected)
        operations = [summary for summary in collected
                      if summary["event"] == "documentdb_local_operation_summary"]
        self.assertEqual(sum(int(summary["completed_count"]) for summary in operations), 1200)
        self.assertEqual(sum(int(summary["failed_count"]) for summary in operations), 600)

    def test_registry_matches_generated_named_codes_when_source_is_available(self):
        # The receiver image need not contain the gateway source tree.
        source = Path(__file__).resolve().parents[3] / "pg_documentdb_gw/include/all_error_mappings_oss_generated.csv"
        if not source.exists():
            self.skipTest("generated OSS source mapping is not installed in the image")
        with source.open(encoding="utf-8", newline="") as stream:
            expected = {row["ErrorName"]: int(row["ExternalErrorCode"])
                        for row in csv.DictReader(stream)
                        if not row["ErrorName"].startswith("Location")}
        self.assertEqual(dict(ERROR_CODES), expected)

    def test_every_named_code_and_integer_spelling_share_replay_and_exact_totals(self):
        for name, code in ERROR_CODES.items():
            with self.subTest(name=name):
                aggregator = Aggregator(self.clocks.clock, self.clocks.wall_clock)
                self.assertEqual(aggregator.ingest([self.point(error_type=name, value=2)])["accepted"], 1)
                self.assertEqual(aggregator.ingest([self.point(error_type=str(code), value=2)])["duplicate"], 1)
                summaries = aggregator.drain()
                self.assert_invariants(summaries)
                self.assertEqual(summaries[1]["error_type"], name)
                self.assertEqual(summaries[1]["error_count"], "2")

    def test_required_codes_are_independently_verified(self):
        expected = {"HostUnreachable": 6, "OutOfDiskSpace": 14031, "Unauthorized": 13,
                    "InvalidPassword": 392, "ExceededMemoryLimit": 146,
                    "ShutdownInProgress": 91, "TooManyLogicalSessions": 261,
                    "ExceededTimeLimit": 50, "InternalError": 1,
                    "AuthenticationFailed": 18, "DuplicateKey": 11000}
        for name, code in expected.items():
            self.assertEqual(ERROR_CODES[name], code)
            self.assertEqual(ERROR_NAMES[str(code)], name)

    def test_different_exact_errors_in_same_category_are_not_replays(self):
        for name in ("HostUnreachable", "OutOfDiskSpace", "ShutdownInProgress", "TooManyLogicalSessions"):
            self.assertEqual(self.aggregator.ingest([self.point(error_type=name)])["accepted"], 1)
        self.assertEqual(self.aggregator.ingest([self.point(error_type="6")])["duplicate"], 1)
        summaries = self.aggregator.drain()
        self.assert_invariants(summaries)
        self.assertEqual(summaries[0]["error_other_count"], "4")
        self.assertEqual({row["error_type"]: row["error_count"] for row in summaries[1:]},
                         {name: "1" for name in ("HostUnreachable", "OutOfDiskSpace",
                                                "ShutdownInProgress", "TooManyLogicalSessions")})

    def test_exact_errors_sum_across_operations_and_unknown_text_is_redacted(self):
        points = [self.point(operation="Find", error_type="HostUnreachable", value=2),
                  self.point(operation="Insert", error_type="6", value=3),
                  self.point(error_type="secret-one", value=4),
                  self.point(error_type="secret-two", value=5)]
        self.aggregator.ingest(points)
        summaries = self.aggregator.drain()
        self.assert_invariants(summaries)
        errors = {row["error_type"]: row["error_count"] for row in summaries
                  if row["event"] == "documentdb_local_error_summary"}
        self.assertEqual(errors, {"HostUnreachable": "5", UNKNOWN_ERROR: "9"})
        self.assertNotIn("secret", repr(summaries) + repr(vars(self.aggregator)))
        self.assertEqual(self.aggregator.drain(), [])

    def test_exact_counter_overflow_across_operations_rejects_all_valid_points(self):
        self.aggregator.ingest([self.point(error_type="6", value=MAX_COUNT)])
        before = repr(self.aggregator._errors), list(self.aggregator._recent.items())
        batch = [self.point(operation="Insert", error_type="HostUnreachable"),
                 self.point(operation="Delete"), self.point(value=0)]
        self.assertEqual(self.aggregator.ingest(batch), dict(accepted=0, rejected=3, duplicate=0))
        self.assertEqual(before, (repr(self.aggregator._errors), list(self.aggregator._recent.items())))
        summaries = self.aggregator.drain()
        self.assert_invariants(summaries)
        self.assertEqual(summaries[1]["error_count"], str(MAX_COUNT))
        self.assertEqual(self.aggregator.ingest(batch)["accepted"], 2)

    def test_fixed_registry_and_unknown_counter_do_not_grow(self):
        self.assertLessEqual(len(ERROR_TYPES), 256)
        self.assertEqual(len(set(ERROR_CODES.values())), len(ERROR_CODES))
        for index in range(1200):
            self.aggregator.ingest([self.point(error_type="private-error-" + str(index),
                                              end_ns=self.point()["end_ns"] + index)])
        self.assertEqual(set(self.aggregator._errors), set(ERROR_TYPES))
        self.assertEqual(self.aggregator._errors[UNKNOWN_ERROR], 1200)
        self.assertEqual(len(self.aggregator._recent), MAX_RECENT_BATCHES)
        self.assertNotIn("private-error", repr(vars(self.aggregator)))
        for error in ("Location55", "55", "28P01", "53100", "0006", "+6", "hostunreachable"):
            self.assertNotIn(error, ERROR_NAMES)


if __name__ == "__main__":
    unittest.main()