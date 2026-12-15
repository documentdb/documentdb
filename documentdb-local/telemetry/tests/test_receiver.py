# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Image tests: python3 -m unittest discover -s telemetry/tests -p test_receiver.py.

Requires the companion image's grpcio, opentelemetry-proto and curl. All real
network traffic stays on loopback; no database or gateway process is required.
"""

from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, redirect_stderr, redirect_stdout
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock
from urllib.parse import parse_qs, urlsplit

import grpc
from opentelemetry.proto.collector.metrics.v1 import metrics_service_pb2 as messages
from opentelemetry.proto.collector.metrics.v1 import metrics_service_pb2_grpc as service
from opentelemetry.proto.metrics.v1 import metrics_pb2 as metrics

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import receiver  # noqa: E402


ENABLED = {"DOCUMENTDB_ERROR_TELEMETRY": "true"}
CANARY = "SECRET_DATABASE_USER_PASSWORD_CANARY"
METADATA = {"active": True, "version": "0.109-0", "platform": "linux", "arch": "x86_64"}


class Source:
    def __init__(self):
        self.value = receiver.SourceSnapshot((1, 1, 1), dict(METADATA))

    def __call__(self):
        return self.value


def export_request(*, metric_name=receiver.OPERATIONS_METRIC, operation="Find", error=None,
                   outcome=None, value=1, temporality=metrics.AGGREGATION_TEMPORALITY_DELTA,
                   monotonic=True, kind="sum", attributes=(), end_ns=None):
    request = messages.ExportMetricsServiceRequest()
    resource = request.resource_metrics.add()
    resource.resource.attributes.add(key="service.name").value.string_value = CANARY
    resource.resource.attributes.add(key="service.version").value.string_value = CANARY
    resource.schema_url = CANARY
    scope = resource.scope_metrics.add()
    scope.scope.name = CANARY
    scope.scope.version = CANARY
    scope.scope.attributes.add(key="secret").value.string_value = CANARY
    scope.schema_url = CANARY
    metric = scope.metrics.add(name=metric_name, description=CANARY, unit=CANARY)
    data = getattr(metric, kind)
    if kind == "sum":
        data.aggregation_temporality = temporality
        data.is_monotonic = monotonic
    end = int(time.time() * 1_000_000_000) if end_ns is None else end_ns
    point = data.data_points.add(start_time_unix_nano=end - 1_000_000_000, time_unix_nano=end)
    if isinstance(value, float):
        point.as_double = value
    elif value is not None:
        point.as_int = value
    if operation is not None:
        point.attributes.add(key="db.operation.name").value.string_value = operation
    if error is not None:
        point.attributes.add(key="error.type").value.string_value = error
    if outcome is not None:
        point.attributes.add(key="docdb.authentication.outcome").value.string_value = outcome
    for key in ("db.namespace", "db.collection.name", "db.user", "db.query.text",
                "docdb.authentication.mechanism", "error.message"):
        point.attributes.add(key=key).value.string_value = CANARY
    for key, text in attributes:
        point.attributes.add(key=key).value.string_value = text
    return request


def first_point(request):
    metric = request.resource_metrics[0].scope_metrics[0].metrics[0]
    return getattr(metric, metric.WhichOneof("data")).data_points[0]


def combine(*requests):
    request = messages.ExportMetricsServiceRequest()
    for other in requests:
        request.resource_metrics.extend(other.resource_metrics)
    return request


@contextmanager
def collector(status=204):
    paths = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            paths.append(self.path)
            self.send_response(status)
            if status == 302:
                self.send_header("Location", "/redirect-must-not-be-followed")
            self.end_headers()

        def log_message(self, _format, *args):
            pass

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.daemon_threads = True
    worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
    worker.start()
    try:
        yield "http://127.0.0.1:" + str(server.server_port) + "/telemetry", paths
    finally:
        server.shutdown()
        server.server_close()
        worker.join(timeout=1)


class ConfigurationTests(unittest.TestCase):
    def test_exact_shell_boolean_vocabulary(self):
        for value in ("true", "1", "yes", "y", "on", "enable", "enabled", "TrUe"):
            self.assertTrue(receiver.parse_boolish(value))
        for value in ("false", "0", "no", "n", "off", "disable", "disabled", "FALSE"):
            self.assertFalse(receiver.parse_boolish(value))
        for value in ("", "true ", " false", "garbage", None, 1):
            self.assertIsNone(receiver.parse_boolish(value))

    def test_enable_optout_presence_ci_and_malformed_controls(self):
        self.assertTrue(receiver.telemetry_enabled({}))
        self.assertFalse(receiver.telemetry_enabled({"DOCUMENTDB_ERROR_TELEMETRY": ""}))
        for key, value in (("DOCUMENTDB_USAGE_TELEMETRY", "false"),
                           ("NO_ANALYTICS", "1"), ("DO_NOT_TRACK", "1"),
                           ("CI", "true"), ("DOCUMENTDB_ERROR_TELEMETRY", "false")):
            self.assertFalse(receiver.telemetry_enabled({key: value}))
        self.assertTrue(receiver.telemetry_enabled(ENABLED))
        self.assertTrue(receiver.telemetry_enabled(dict(ENABLED, DOCUMENTDB_USAGE_TELEMETRY="")))
        for key in ("NO_ANALYTICS", "DO_NOT_TRACK"):
            for value in ("", "true", "1", "garbage", "false "):
                with self.subTest(key=key, value=value):
                    self.assertFalse(receiver.telemetry_enabled(dict(ENABLED, **{key: value})))
            for value in ("0", "false", "no", "off", "disabled"):
                self.assertTrue(receiver.telemetry_enabled(dict(ENABLED, **{key: value})))
        for key in ("CI", "GITHUB_ACTIONS", "TF_BUILD"):
            for value in ("true", "false", "0", "malformed", " "):
                self.assertFalse(receiver.telemetry_enabled(dict(ENABLED, **{key: value})))
            self.assertTrue(receiver.telemetry_enabled(dict(ENABLED, **{key: ""})))
        for key in ("DOCUMENTDB_ERROR_TELEMETRY", "DOCUMENTDB_USAGE_TELEMETRY"):
            for value in ("false", "0", "unknown", "true "):
                self.assertFalse(receiver.telemetry_enabled(dict(ENABLED, **{key: value})))

    def test_disabled_main_and_factory_do_not_initialize_anything(self):
        with mock.patch.object(grpc, "server") as server, \
                mock.patch.object(receiver, "CurlSender") as sender:
            for env in ({"DOCUMENTDB_ERROR_TELEMETRY": "false"}, dict(ENABLED, NO_ANALYTICS=""), dict(ENABLED, CI="false")):
                self.assertEqual(receiver.main(env), 0)
                self.assertIsNone(receiver.create_receiver(env=env, source_provider=mock.Mock()))
            server.assert_not_called()
            sender.assert_not_called()

    def test_interval_is_bounded(self):
        self.assertEqual(receiver.export_interval({}), 3600)
        for value, expected in (("0", 60), ("59", 60), ("60", 60), ("86401", 86400),
                                ("bad", 3600), ("1 " , 3600), ("9" * 100, 3600)):
            self.assertEqual(receiver.export_interval({"DOCUMENTDB_ERROR_TELEMETRY_INTERVAL_S": value}), expected)
        self.assertEqual(receiver.export_interval({"DOCUMENTDB_USAGE_TELEMETRY_INTERVAL_S": "120"}), 120)

    def test_invalid_main_config_is_silent_and_does_not_bind(self):
        stdout, stderr = io.StringIO(), io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr), \
                mock.patch.object(receiver, "create_receiver") as create:
            self.assertEqual(receiver.main(dict(ENABLED, DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT="https://user:secret@host")), 0)
            create.assert_not_called()
        self.assertEqual(stdout.getvalue() + stderr.getvalue(), "")


class SourceTests(unittest.TestCase):
    def test_exact_unknown_fallbacks_are_accepted_but_other_values_are_not(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.json"
            for key in ("version", "platform", "arch"):
                with self.subTest(field=key, value="unknown"):
                    metadata = dict(METADATA, **{key: "unknown"})
                    path.write_text(json.dumps(metadata), encoding="utf-8")
                    snapshot = receiver.read_source(path)
                    self.assertIsNotNone(snapshot)
                    self.assertEqual(snapshot.metadata, metadata)
                for value in ("", "UNKNOWN", "unknown ", "unknown\n", CANARY, None, 1):
                    with self.subTest(field=key, value=value):
                        path.write_text(json.dumps(dict(METADATA, **{key: value})), encoding="utf-8")
                        self.assertIsNone(receiver.read_source(path))

    def test_missing_inactive_invalid_and_size_limit(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.json"
            self.assertIsNone(receiver.read_source(path))
            for data in (b"", b"{bad", b"[]", b"\xff", b" " * 2049,
                         b'{"active":true,"active":false}',
                         json.dumps(dict(METADATA, active="true")).encode(),
                         json.dumps(dict(METADATA, version=CANARY)).encode(),
                         json.dumps(dict(METADATA, version="1.2\nsecret")).encode(),
                         json.dumps(dict(METADATA, platform=CANARY)).encode(),
                         json.dumps(dict(METADATA, arch=CANARY)).encode()):
                path.write_bytes(data)
                self.assertIsNone(receiver.read_source(path))
            path.write_text(json.dumps(dict(METADATA, active=False)), encoding="utf-8")
            self.assertFalse(receiver.read_source(path).metadata["active"])
            path.write_text(json.dumps(dict(METADATA, secret=CANARY)), encoding="utf-8")
            snapshot = receiver.read_source(path)
            self.assertEqual(snapshot.metadata, METADATA)
            self.assertNotIn(CANARY, repr(snapshot))
            path.write_bytes(json.dumps(METADATA).encode().ljust(2048, b" "))
            self.assertIsNotNone(receiver.read_source(path))
            path.write_bytes(path.read_bytes() + b" ")
            with mock.patch.object(receiver.os, "open", wraps=os.open) as opening:
                self.assertIsNone(receiver.read_source(path))
                opening.assert_not_called()

    def test_symlink_directory_and_fifo_are_not_opened(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.json"
            path.write_text(json.dumps(METADATA), encoding="utf-8")
            link = Path(directory) / "link.json"
            link.symlink_to(path)
            fifo = Path(directory) / "fifo"
            os.mkfifo(fifo)
            for candidate in (link, fifo, Path(directory)):
                self.assertIsNone(receiver.read_source(candidate))

    def test_inode_and_mtime_change_generation_and_reset_pending_counts(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.json"
            path.write_text(json.dumps(METADATA), encoding="utf-8")
            bridge = receiver.Bridge(lambda: receiver.read_source(path), env=ENABLED)
            request = export_request(value=9)
            bridge.ingest(request)
            before = receiver.read_source(path)
            info = path.stat()
            os.utime(path, ns=(info.st_atime_ns, info.st_mtime_ns + 1_000_000))
            self.assertNotEqual(before.generation, receiver.read_source(path).generation)
            self.assertEqual(len(bridge.snapshot()), 1)
            bridge.ingest(request)
            replacement = path.with_suffix(".new")
            replacement.write_text(json.dumps(dict(METADATA, version="0.110-0")), encoding="utf-8")
            os.replace(replacement, path)
            events = bridge.snapshot()
            self.assertEqual(len(events), 1)
            self.assertEqual(events[0]["version"], "0.110-0")
            self.assertEqual(events[0]["received_exports"], "0")
            bridge.ingest(request)  # Generation reset also forgets the old replay cache.
            self.assertEqual(bridge.snapshot()[0]["completed_count"], "9")
            bridge.ingest(export_request(value=11))
            path.unlink()
            self.assertEqual(bridge.snapshot(), [])
            path.write_text(json.dumps(METADATA), encoding="utf-8")
            self.assertEqual(len(bridge.snapshot()), 1)


class ReceiverTests(unittest.TestCase):
    def setUp(self):
        self.source = Source()
        self.receiver = receiver.create_receiver(port=0, env=ENABLED, source_provider=self.source)
        self.addCleanup(self.receiver.stop)
        self.channel = grpc.insecure_channel("127.0.0.1:" + str(self.receiver.port))
        self.addCleanup(self.channel.close)
        grpc.channel_ready_future(self.channel).result(timeout=3)
        self.stub = service.MetricsServiceStub(self.channel)

    def export(self, request):
        return self.stub.Export(request, timeout=3)

    def test_unknown_source_metadata_reaches_http_without_bypassing_consent(self):
        cases = [dict(METADATA, **{key: "unknown"}) for key in ("version", "platform", "arch")]
        cases.append(dict(METADATA, version="unknown", platform="unknown", arch="unknown"))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "source.json"
            for metadata in cases:
                with self.subTest(metadata=metadata):
                    path.write_text(json.dumps(metadata), encoding="utf-8")
                    self.source.value = receiver.read_source(path)
                    response = self.export(export_request(value=7, error="Unauthorized"))
                    self.assertEqual(response.partial_success.rejected_data_points, 0)
                    with collector() as (endpoint, paths):
                        stats = self.receiver.bridge.flush(receiver.CurlSender(endpoint))
                    self.assertEqual(stats, {"delivered_events": 3, "failed_events": 0, "dropped_events": 0})
                    events = [dict((key, values[0]) for key, values in parse_qs(urlsplit(url).query).items())
                              for url in paths]
                    self.assertEqual(len(events), 3)
                    for event in events:
                        for key in ("version", "platform", "arch"):
                            self.assertEqual(event[key], metadata[key])
                    summary = next(event for event in events if event["event"] == "documentdb_local_operation_summary")
                    self.assertEqual(summary["completed_count"], "7")
                    self.assertEqual(summary["failed_count"], "7")
                    error = next(event for event in events if event["event"] == "documentdb_local_error_summary")
                    self.assertEqual(error["error_type"], "Unauthorized")
                    self.assertEqual(error["error_count"], "7")
                    path.write_text(json.dumps(dict(metadata, active=False)), encoding="utf-8")
                    self.source.value = receiver.read_source(path)
                    self.export(export_request(value=11))
                    self.assertEqual(self.receiver.bridge.snapshot(), [])

    def test_delta_namespace_aggregation_replay_and_transport_redaction(self):
        now = int(time.time() * 1_000_000_000)
        first = export_request(value=2, error="DuplicateKey", end_ns=now)
        second = export_request(value=3, error="DuplicateKey", end_ns=now)
        first_point(first).attributes.add(key="db.namespace").value.string_value = "SECRET_NAMESPACE_ONE"
        first_point(second).attributes.add(key="db.namespace").value.string_value = "SECRET_NAMESPACE_TWO"
        point = first_point(first)
        point.exemplars.add(as_int=1, trace_id=b"secret", span_id=b"secret")
        batch = combine(first, second)
        self.export(batch)
        self.export(batch)
        stdout, stderr = io.StringIO(), io.StringIO()
        with collector() as (endpoint, paths), redirect_stdout(stdout), redirect_stderr(stderr):
            self.receiver.bridge.flush(receiver.CurlSender(endpoint))
        self.assertEqual(len(paths), 3)
        events = [dict((key, values[0]) for key, values in parse_qs(urlsplit(path).query).items())
                  for path in paths]
        summary = next(event for event in events if event["event"].endswith("operation_summary"))
        heartbeat = next(event for event in events if event["event"].endswith("heartbeat"))
        error = next(event for event in events if event["event"] == "documentdb_local_error_summary")
        self.assertEqual(error["error_type"], "DuplicateKey")
        self.assertEqual(error["error_count"], "5")
        self.assertTrue(all(event["schema_version"] == "otel_v2" for event in events))
        self.assertEqual(summary["completed_count"], "5")
        self.assertEqual(summary["failed_count"], "5")
        self.assertEqual(summary["error_duplicate_key_count"], "5")
        self.assertEqual(summary["version"], METADATA["version"])
        self.assertEqual(heartbeat["received_exports"], "2")
        self.assertEqual(heartbeat["duplicate_points"], "2")
        self.assertNotIn("SECRET", repr(paths))
        self.assertNotIn("namespace", repr(paths))
        self.assertNotIn("mechanism", repr(paths))
        self.assertNotIn("trace", repr(paths))
        self.assertEqual(stdout.getvalue() + stderr.getvalue(), "")
        self.assertEqual(len(self.receiver.bridge.snapshot()), 1)

    def test_only_exact_delta_monotonic_integer_sum_is_ingested(self):
        invalid = [export_request(temporality=metrics.AGGREGATION_TEMPORALITY_CUMULATIVE),
                   export_request(temporality=metrics.AGGREGATION_TEMPORALITY_UNSPECIFIED),
                   export_request(monotonic=False), export_request(kind="gauge"),
                   export_request(metric_name="docdb.gateway.operations.extra"),
                   export_request(metric_name=CANARY), export_request(value=-1),
                   export_request(value=1.0), export_request(value=None),
                   export_request(operation=None)]
        no_record = export_request()
        first_point(no_record).flags = metrics.DATA_POINT_FLAGS_NO_RECORDED_VALUE_MASK
        invalid.append(no_record)
        batch = combine(*invalid)
        response = self.export(batch)
        self.assertEqual(response.partial_success.rejected_data_points, len(invalid))
        heartbeat, = self.receiver.bridge.snapshot()
        self.assertEqual(heartbeat["rejected_points"], str(len(invalid)))
        self.export(export_request(value=0))
        self.assertEqual(self.receiver.bridge.snapshot()[0]["rejected_points"], "0")

    def test_duplicate_expected_attribute_keys_and_wrong_anyvalue_types_reject(self):
        invalid = []
        for key in ("db.operation.name", "error.type", "docdb.authentication.outcome"):
            is_auth = key == "docdb.authentication.outcome"
            metric_name = receiver.AUTHENTICATION_METRIC if is_auth else receiver.OPERATIONS_METRIC
            kwargs = dict(metric_name=metric_name, error="BadValue", outcome="failure")
            duplicate = export_request(**kwargs)
            first_point(duplicate).attributes.add(key=key).value.string_value = CANARY
            invalid.append(duplicate)
            for field, value in (("int_value", 18), ("bool_value", True), ("bytes_value", b"secret")):
                wrong = export_request(**kwargs)
                attr = next(attr for attr in first_point(wrong).attributes if attr.key == key)
                attr.value.Clear()
                setattr(attr.value, field, value)
                invalid.append(wrong)
        response = self.export(combine(*invalid))
        self.assertEqual(response.partial_success.rejected_data_points, len(invalid))
        self.assertEqual(len(self.receiver.bridge.snapshot()), 1)

    def test_authentication_outcomes_remain_separate_from_operation_errors(self):
        self.export(combine(
            export_request(operation="SaslStart", error="InternalError", value=2),
            export_request(metric_name=receiver.AUTHENTICATION_METRIC, outcome="failure", value=7),
            export_request(metric_name=receiver.AUTHENTICATION_METRIC, outcome="success", value=3),
            export_request(metric_name=receiver.AUTHENTICATION_METRIC, outcome=CANARY),
        ))
        operation, auth, error, heartbeat = self.receiver.bridge.snapshot()
        self.assertEqual(operation["completed_count"], "2")
        self.assertEqual(operation["error_authentication_count"], "0")
        self.assertEqual(operation["error_internal_count"], "2")
        self.assertEqual(auth["success_count"], "3")
        self.assertEqual(auth["failed_count"], "7")
        self.assertEqual(error["error_type"], "InternalError")
        self.assertEqual(error["error_count"], "2")
        self.assertEqual(heartbeat["rejected_points"], "1")
        self.assertNotIn(CANARY, repr((operation, auth, heartbeat)))

    def test_unrecognized_operation_and_error_are_fixed_buckets_not_raw_strings(self):
        self.export(export_request(operation=CANARY, error=CANARY))
        summary, error, _ = self.receiver.bridge.snapshot()
        self.assertEqual(summary["operation"], "other")
        self.assertEqual(summary["error_other_count"], "1")
        self.assertEqual(error["error_type"], "UnknownError")
        self.assertNotIn(CANARY, repr(vars(self.receiver.bridge._aggregator)))

    def test_inactive_missing_or_malformed_source_never_ingests_or_exports(self):
        for value in (None, receiver.SourceSnapshot((2,), dict(METADATA, active=False)),
                      receiver.SourceSnapshot((3,), dict(METADATA, active="true")),
                      receiver.SourceSnapshot((4,), dict(METADATA, arch=CANARY))):
            self.source.value = value
            self.export(export_request())
            with mock.patch.object(self.receiver.bridge._aggregator, "ingest") as ingest:
                self.export(export_request())
                ingest.assert_not_called()
            sender = mock.Mock()
            self.receiver.bridge.flush(sender)
            sender.assert_not_called()
        self.source.value = receiver.SourceSnapshot((5,), dict(METADATA))
        self.assertEqual(len(self.receiver.bridge.snapshot()), 1)

    def test_injected_clocks_and_metadata_transition_reset_health_window(self):
        clock, wall = [1000.0], [1_800_000_000.0]
        bridge = receiver.Bridge(self.source, env=ENABLED, clock=lambda: clock[0], wall_clock=lambda: wall[0])
        bridge.ingest(export_request(end_ns=int(wall[0] * 1_000_000_000)))
        clock[0] += 65
        wall[0] += 65
        heartbeat = bridge.snapshot()[-1]
        self.assertEqual(heartbeat["window_duration_s"], "65")
        self.assertEqual(heartbeat["received_exports"], "1")
        self.assertEqual(heartbeat["last_received_age_s"], "65")
        self.assertEqual(heartbeat["collection_interval_s"], "60")
        self.source.value = receiver.SourceSnapshot((8,), dict(METADATA, version="0.111-0"))
        heartbeat, = bridge.snapshot()
        self.assertEqual(heartbeat["window_duration_s"], "0")
        self.assertEqual(heartbeat["received_exports"], "0")
        self.assertEqual(heartbeat["last_received_age_s"], "unknown")

    def test_exact_error_aliases_and_same_category_replays_over_rpc(self):
        now = int(time.time() * 1_000_000_000)
        self.export(export_request(error="HostUnreachable", value=3, end_ns=now))
        self.export(export_request(error="6", value=3, end_ns=now))
        self.export(export_request(error="OutOfDiskSpace", value=3, end_ns=now))
        self.export(export_request(error="14031", value=3, end_ns=now))
        events = self.receiver.bridge.snapshot()
        self.assertEqual(events[0]["completed_count"], "6")
        self.assertEqual(events[0]["error_other_count"], "6")
        self.assertEqual({event["error_type"]: event["error_count"] for event in events
                          if event["event"] == "documentdb_local_error_summary"},
                         {"HostUnreachable": "3", "OutOfDiskSpace": "3"})
        self.assertEqual(events[-1]["duplicate_points"], "2")

    def test_idle_and_never_accepted_freshness_are_distinct(self):
        clock, wall = [1000.0], [1_800_000_000.0]
        bridge = receiver.Bridge(self.source, env=ENABLED, clock=lambda: clock[0], wall_clock=lambda: wall[0])
        self.assertEqual(bridge.snapshot()[-1]["last_received_age_s"], "unknown")
        invalid = export_request(value=-1, end_ns=int(wall[0] * 1_000_000_000))
        bridge.ingest(invalid)
        bridge.ingest(export_request(value=0, end_ns=int(wall[0] * 1_000_000_000)))
        heartbeat, = bridge.snapshot()
        self.assertEqual(heartbeat["received_exports"], "2")
        self.assertEqual(heartbeat["last_received_age_s"], "unknown")
        accepted = export_request(end_ns=int(wall[0] * 1_000_000_000))
        bridge.ingest(accepted)
        self.assertEqual(bridge.snapshot()[-1]["last_received_age_s"], "0")
        clock[0] += 125.9
        # Invalid and replayed input cannot masquerade as newly accepted counts.
        bridge.ingest(invalid)
        bridge.ingest(accepted)
        heartbeat, = bridge.snapshot()
        self.assertEqual(heartbeat["last_received_age_s"], "125")
        self.assertEqual(heartbeat["duplicate_points"], "1")
        clock[0] -= 200
        self.assertEqual(bridge.snapshot()[-1]["last_received_age_s"], "0")

    def test_point_limit_rejects_entire_export_without_partial_ingest(self):
        request = export_request()
        data = request.resource_metrics[0].scope_metrics[0].metrics[0].sum
        template = metrics.NumberDataPoint()
        template.CopyFrom(data.data_points[0])
        for _ in range(receiver.MAX_BATCH_POINTS):
            data.data_points.add().CopyFrom(template)
        response = self.export(request)
        self.assertEqual(response.partial_success.rejected_data_points, receiver.MAX_BATCH_POINTS + 1)
        heartbeat, = self.receiver.bridge.snapshot()
        self.assertEqual(heartbeat["rejected_points"], str(receiver.MAX_BATCH_POINTS + 1))

    def test_point_limit_counts_subsequent_metrics_as_rejected(self):
        request = export_request()
        data = request.resource_metrics[0].scope_metrics[0].metrics[0].sum
        template = metrics.NumberDataPoint()
        template.CopyFrom(data.data_points[0])
        for _ in range(receiver.MAX_BATCH_POINTS):
            data.data_points.add().CopyFrom(template)
        request = combine(request, *(export_request() for _ in range(7)))
        points, rejected, oversized = receiver.sanitize_request(request)
        self.assertEqual(points, [])
        self.assertTrue(oversized)
        self.assertEqual(rejected, receiver.MAX_BATCH_POINTS + 8)

    def test_bad_wire_payload_and_receive_size_limit_do_not_reach_bridge(self):
        raw_call = self.channel.unary_unary(
            "/opentelemetry.proto.collector.metrics.v1.MetricsService/Export",
            request_serializer=lambda value: value,
            response_deserializer=messages.ExportMetricsServiceResponse.FromString,
        )
        stdout, stderr = io.StringIO(), io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr):
            for payload in (b"\xff", b"x" * (receiver.MAX_RECEIVE_BYTES + 1)):
                with self.assertRaises(grpc.RpcError):
                    raw_call(payload, timeout=3)
        self.assertEqual(self.receiver.bridge.snapshot()[0]["received_exports"], "0")
        self.assertNotIn(CANARY, stdout.getvalue() + stderr.getvalue())

    def test_loopback_only_and_rpc_executor_bounds(self):
        self.assertEqual(self.receiver.executor._max_workers, 2)
        self.assertGreater(self.receiver.port, 0)
        for host in ("0.0.0.0", "::", "::1", "localhost", "127.0.0.2"):
            with self.assertRaises(ValueError):
                receiver.create_receiver(host=host, port=0, env=ENABLED)
        for port in (-1, 65536, True, "4317"):
            with self.assertRaises(ValueError):
                receiver.create_receiver(port=port, env=ENABLED)

    def test_concurrent_exports_and_snapshots_do_not_duplicate_counts(self):
        requests = [export_request(value=index + 1) for index in range(10)]
        with ThreadPoolExecutor(max_workers=2) as pool:
            list(pool.map(self.export, requests))
        summaries = self.receiver.bridge.snapshot()
        self.assertEqual(summaries[0]["completed_count"], "55")
        self.assertEqual(summaries[-1]["received_exports"], "10")


class TransportTests(unittest.TestCase):
    def event(self):
        return receiver.Bridge(Source(), env=ENABLED).snapshot()[0]

    def test_endpoint_validation_and_strict_outbound_schema(self):
        for endpoint in ("https://example.test/telemetry", "http://127.0.0.1:123/telemetry", "http://[::1]:123"):
            self.assertEqual(receiver.validate_endpoint(endpoint), endpoint)
        for endpoint in ("http://example.test", "http://localhost", "ftp://127.0.0.1", "file:///tmp/x",
                         "https://user:secret@example.test", "https://user@example.test", "https://host/?x=1",
                         "https://host/?", "https://host/#", "https://host/#secret", "https://host/\nsecret",
                         "https://host/%0asecret", "https://host/ secret", "https://host\\secret", "https://",
                         "https://host:0", "https://host:65536", "https://host:bad"):
            with self.subTest(endpoint=endpoint), self.assertRaises(ValueError):
                receiver.validate_endpoint(endpoint)
        event = self.event()
        for changes in ({"user": CANARY}, {"event": CANARY}, {"version": CANARY}, {"arch": CANARY},
                        {"received_exports": CANARY}, {"window_start": "-1"}, {"db_system": CANARY}):
            with self.assertRaises(ValueError):
                receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(event, **changes))
        with self.assertRaises(ValueError):
            receiver.event_url("https://host/" + "x" * 2048, event)

    def test_new_event_allowlists_numeric_fields_and_freshness_enum(self):
        bridge = receiver.Bridge(Source(), env=ENABLED)
        bridge.ingest(combine(export_request(error="InvalidPassword"),
                              export_request(metric_name=receiver.AUTHENTICATION_METRIC, outcome="success")))
        events = bridge.snapshot()
        self.assertEqual(len(events), 4)
        for event in events:
            self.assertEqual(event["schema_version"], "otel_v2")
            url = receiver.event_url(receiver.DEFAULT_ENDPOINT, event)
            decoded = {key: values[0] for key, values in parse_qs(urlsplit(url).query).items()}
            self.assertEqual(decoded, event)
            for changes in ({"schema_version": "otel_v1"}, {"raw_message": CANARY}):
                with self.assertRaises(ValueError):
                    receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(event, **changes))
            numeric = (receiver._EVENT_FIELDS[event["event"]] | {"window_start", "window_duration_s"}) - {
                "operation", "error_type"}
            for field in numeric:
                for value in ("-1", "1.0", "true", "", CANARY, str(receiver.MAX_COUNT + 1), 1):
                    with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                        receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(event, **{field: value}))
                if field != "last_received_age_s":
                    with self.assertRaises(ValueError):
                        receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(event, **{field: "unknown"}))
        error = next(event for event in events if event["event"] == "documentdb_local_error_summary")
        for name in (CANARY, "392", "InvalidPassword secret", "invalidpassword"):
            with self.assertRaises(ValueError):
                receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(error, error_type=name))
        with self.assertRaises(ValueError):
            receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(error, error_count="0"))
        heartbeat = events[-1]
        receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(heartbeat, last_received_age_s="unknown"))
        for age in ("never", "Unknown", " unknown"):
            with self.assertRaises(ValueError):
                receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(heartbeat, last_received_age_s=age))
        with self.assertRaises(ValueError):
            receiver.event_url(receiver.DEFAULT_ENDPOINT, dict(heartbeat, collection_interval_s="61"))

    def test_curl_timeout_no_retry_no_output_and_exact_flags(self):
        runner = mock.Mock(side_effect=subprocess.TimeoutExpired("curl", 3, output=CANARY, stderr=CANARY))
        sender = receiver.CurlSender("https://example.test/telemetry", runner=runner)
        stdout, stderr = io.StringIO(), io.StringIO()
        with redirect_stdout(stdout), redirect_stderr(stderr):
            self.assertFalse(sender(self.event()))
        runner.assert_called_once()
        args, kwargs = runner.call_args
        argv, = args
        for option, value in (("--connect-timeout", "1"), ("--max-redirs", "0"),
                              ("--proto", "=https,http"), ("--noproxy", "*"), ("--output", "/dev/null")):
            self.assertEqual(argv[argv.index(option) + 1], value)
        self.assertEqual(argv[:2], ["curl", "--disable"])
        self.assertIn("--silent", argv)
        self.assertIn("--fail", argv)
        self.assertIn("--globoff", argv)
        self.assertFalse(kwargs["shell"])
        self.assertLessEqual(kwargs["timeout"], 4)
        for stream in ("stdin", "stderr"):
            self.assertEqual(kwargs[stream], subprocess.DEVNULL)
        self.assertEqual(kwargs["stdout"], subprocess.PIPE)
        self.assertEqual(argv[argv.index("--write-out") + 1], "%{http_code}")
        self.assertEqual(stdout.getvalue() + stderr.getvalue(), "")
        self.assertNotIn(CANARY, repr(runner.call_args))

    def test_http_failure_and_redirect_are_never_retried_or_followed(self):
        for status in (500, 302):
            with collector(status) as (endpoint, paths):
                result = receiver.send_events([self.event()], receiver.CurlSender(endpoint))
                self.assertEqual(result, {"delivered_events": 0, "failed_events": 1, "dropped_events": 0})
            self.assertEqual(len(paths), 1)

    def test_curl_path_globs_cannot_expand_one_event_into_multiple_requests(self):
        for suffix in ("/{one,two}", "/[1-3]"):
            with collector() as (endpoint, paths):
                self.assertTrue(receiver.CurlSender(endpoint + suffix)(self.event()))
            self.assertEqual(len(paths), 1)
            self.assertEqual(urlsplit(paths[0]).path, "/telemetry" + suffix)

    def test_drained_data_is_not_retried_after_sender_failure(self):
        bridge = receiver.Bridge(Source(), env=ENABLED)
        bridge.ingest(export_request(value=7))
        sent = []

        def failed(event, timeout_s):
            sent.append(event)
            raise TimeoutError(CANARY)

        bridge.flush(failed)
        bridge.flush(failed)
        summaries = [event for event in sent if event["event"].endswith("operation_summary")]
        self.assertEqual(len(summaries), 1)
        self.assertEqual(summaries[0]["completed_count"], "7")

    def test_maximum_batch_uses_fixed_workers_and_timeout_budget(self):
        bridge = receiver.Bridge(Source(), env=ENABLED)
        requests = [export_request(operation=name) for name in receiver.OPERATIONS]
        requests.append(export_request(metric_name=receiver.AUTHENTICATION_METRIC, outcome="failure"))
        bridge.ingest(combine(*requests))
        events = bridge.snapshot()
        self.assertEqual(len(events), 11)
        seen = []
        lock = threading.Lock()

        def sender(event, timeout_s):
            self.assertGreater(timeout_s, 0)
            self.assertLessEqual(timeout_s, receiver.EXPORT_BUDGET_S)
            with lock:
                seen.append(event)
            return True

        with mock.patch.object(receiver, "ThreadPoolExecutor", wraps=ThreadPoolExecutor) as pool:
            stats = receiver.send_events(events, sender)
        self.assertEqual(pool.call_args.kwargs["max_workers"], 10)
        self.assertEqual(len(seen), 11)
        self.assertEqual(stats, dict(delivered_events=11, failed_events=0, dropped_events=0))

    def test_full_registry_snapshot_and_transport_are_not_truncated(self):
        bridge = receiver.Bridge(Source(), env=ENABLED)
        requests = [export_request(operation=name, error="HostUnreachable") for name in receiver.OPERATIONS]
        requests.extend(export_request(error=name) for name in receiver.ERROR_TYPES)
        requests.append(export_request(metric_name=receiver.AUTHENTICATION_METRIC, outcome="failure"))
        bridge.ingest(combine(*requests))
        events = bridge.snapshot()
        self.assertEqual(len(events), receiver.MAX_EXPORT_EVENTS)
        seen = []
        lock = threading.Lock()

        def sender(event, timeout_s):
            receiver.event_url(receiver.DEFAULT_ENDPOINT, event)
            with lock:
                seen.append(event)
            return True

        stats = receiver.send_events(events, sender)
        self.assertEqual(stats, dict(delivered_events=len(events), failed_events=0, dropped_events=0))
        self.assertCountEqual(seen, events)
        errors = [event for event in seen if event["event"] == "documentdb_local_error_summary"]
        operations = [event for event in seen if event["event"] == "documentdb_local_operation_summary"]
        self.assertEqual(len(errors), len(receiver.ERROR_TYPES))
        self.assertEqual(sum(int(event["error_count"]) for event in errors),
                         sum(int(event["failed_count"]) for event in operations))
        self.assertEqual(len(bridge.snapshot()), 1)
        with self.assertRaises(ValueError):
            receiver.send_events(events + [events[-1]], sender)

    def test_false_none_exception_and_true_sender_results_are_accounted(self):
        for result, success in ((False, False), (None, False), (True, True), (1, False)):
            with self.subTest(result=result):
                stats = receiver.send_events([self.event()], mock.Mock(return_value=result))
                self.assertEqual(stats, dict(delivered_events=int(success),
                                            failed_events=int(not success), dropped_events=0))
        stats = receiver.send_events([self.event()], mock.Mock(side_effect=RuntimeError(CANARY)))
        self.assertEqual(stats, dict(delivered_events=0, failed_events=1, dropped_events=0))
        self.assertEqual(receiver.send_events([], mock.Mock()),
                         dict(delivered_events=0, failed_events=0, dropped_events=0))

    def test_deadline_drops_unattempted_slices_and_reports_loss_next_window(self):
        bridge = receiver.Bridge(Source(), env=ENABLED)
        bridge.ingest(combine(*(export_request(error=name) for name in receiver.ERROR_TYPES)))
        attempted = []
        lock = threading.Lock()
        release = threading.Event()
        finished = threading.Event()

        def slow_sender(event, timeout_s):
            with lock:
                attempted.append(event)
            release.wait(timeout=1)
            finished.set()
            return True

        try:
            started = time.monotonic()
            with mock.patch.object(receiver, "EXPORT_BUDGET_S", 0.05):
                stats = bridge.flush(slow_sender)
            self.assertLess(time.monotonic() - started, 0.5)
            self.assertEqual(stats["delivered_events"], 0)
            self.assertGreater(stats["failed_events"], 0)
            self.assertLessEqual(stats["failed_events"], receiver.EXPORT_WORKERS)
            self.assertEqual(stats["dropped_events"] + stats["failed_events"], len(receiver.ERROR_TYPES) + 2)
            self.assertGreater(stats["dropped_events"], 0)
            release.set()
            self.assertTrue(finished.wait(timeout=1))
            heartbeat, = bridge.snapshot()
            self.assertEqual(heartbeat["delivery_failed_events"], str(stats["failed_events"]))
            self.assertEqual(heartbeat["delivery_dropped_events"], str(stats["dropped_events"]))
            self.assertEqual(len(attempted), stats["failed_events"])
            heartbeat, = bridge.snapshot()
            self.assertEqual(heartbeat["delivery_failed_events"], "0")
            self.assertEqual(heartbeat["delivery_dropped_events"], "0")
        finally:
            release.set()

    def test_loss_counts_do_not_follow_a_replaced_source(self):
        source = Source()
        bridge = receiver.Bridge(source, env=ENABLED)
        bridge.ingest(export_request(error="HostUnreachable"))

        def replaced(event, timeout_s):
            source.value = receiver.SourceSnapshot((9,), dict(METADATA))
            return False

        stats = bridge.flush(replaced)
        self.assertEqual(stats["failed_events"], 3)
        heartbeat, = bridge.snapshot()
        self.assertEqual(heartbeat["delivery_failed_events"], "0")
        self.assertEqual(heartbeat["last_received_age_s"], "unknown")

    def test_failed_delivery_counts_saturate_and_do_not_retry_error_summaries(self):
        bridge = receiver.Bridge(Source(), env=ENABLED)
        bridge.ingest(export_request(error="OutOfDiskSpace", value=99))
        failed = mock.Mock(return_value=False)
        stats = bridge.flush(failed)
        self.assertEqual(stats["failed_events"], 3)
        errors = [call.args[0] for call in failed.call_args_list
                  if call.args[0]["event"] == "documentdb_local_error_summary"]
        self.assertEqual(len(errors), 1)
        self.assertEqual(errors[0]["error_count"], "99")
        heartbeat, = bridge.snapshot()
        self.assertEqual(heartbeat["delivery_failed_events"], "3")
        self.assertEqual(heartbeat["delivery_dropped_events"], "0")
        # An overlapping delivery result cannot overflow the local coverage fields.
        def already_full(event, timeout_s):
            with bridge._lock:
                bridge._delivery_failed = receiver.MAX_COUNT
            return False
        bridge.flush(already_full)
        self.assertEqual(bridge.snapshot()[0]["delivery_failed_events"], str(receiver.MAX_COUNT))

    def test_signal_handler_only_sets_event_and_final_drain_is_ordered(self):
        stopped = threading.Event()
        fake = mock.Mock()
        handlers = {}

        def register(number, handler):
            handlers[number] = handler
            return None

        def wait_for_stop(_interval):
            handlers[receiver.signal.SIGTERM](receiver.signal.SIGTERM, None)
            fake.stop.assert_not_called()
            fake.bridge.flush.assert_not_called()
            return True

        with mock.patch.object(receiver, "create_receiver", return_value=fake), \
                mock.patch.object(receiver.signal, "signal", side_effect=register), \
                mock.patch.object(stopped, "wait", side_effect=wait_for_stop), \
                redirect_stdout(io.StringIO()) as output:
            sender = mock.Mock()
            self.assertEqual(receiver.main(ENABLED, sender=sender, stop_event=stopped), 0)
        self.assertTrue(stopped.is_set())
        self.assertEqual(fake.mock_calls, [mock.call.stop(), mock.call.bridge.flush(sender)])
        self.assertEqual(output.getvalue().count("[TELEMETRY]"), 1)
        self.assertNotIn(receiver.DEFAULT_ENDPOINT, output.getvalue())
        self.assertNotIn(receiver.DEFAULT_METADATA_FILE, output.getvalue())

    def test_cleanup_failures_stay_silent_and_restore_signal_handlers(self):
        for failed_method in ("stop", "flush"):
            fake = mock.Mock()
            if failed_method == "stop":
                fake.stop.side_effect = RuntimeError(CANARY)
            else:
                fake.bridge.flush.side_effect = RuntimeError(CANARY)
            stopped = threading.Event()
            stopped.set()
            stdout, stderr = io.StringIO(), io.StringIO()
            with mock.patch.object(receiver, "create_receiver", return_value=fake), \
                    mock.patch.object(receiver.signal, "signal", return_value="old-handler") as signals, \
                    redirect_stdout(stdout), redirect_stderr(stderr):
                self.assertEqual(receiver.main(ENABLED, sender=mock.Mock(), stop_event=stopped), 0)
            self.assertEqual(signals.call_count, 4)
            self.assertEqual(signals.call_args_list[-2:], [
                mock.call(receiver.signal.SIGTERM, "old-handler"),
                mock.call(receiver.signal.SIGINT, "old-handler"),
            ])
            fake.stop.assert_called_once()
            fake.bridge.flush.assert_called_once()
            self.assertNotIn(CANARY, stdout.getvalue() + stderr.getvalue())

    def test_stop_during_periodic_send_fits_bundled_collector_grace(self):
        stopped = threading.Event()
        fake = mock.Mock()
        bridge = receiver.Bridge(Source(), env=ENABLED)
        fake.bridge.flush.side_effect = bridge.flush
        sent = []

        def sender(event, timeout_s):
            stopped.set()
            sent.append(event)
            time.sleep(timeout_s)

        # Scale the transport deadline, preserving the two consecutive sends
        # that occur when a stop arrives during a periodic export.
        started = time.monotonic()
        with mock.patch.object(receiver, "EXPORT_BUDGET_S", 0.05), \
                mock.patch.object(receiver, "create_receiver", return_value=fake), \
                mock.patch.object(receiver.signal, "signal", return_value=None), \
                mock.patch.object(stopped, "wait", side_effect=lambda _: stopped.is_set()), \
                redirect_stdout(io.StringIO()):
            self.assertEqual(receiver.main(ENABLED, sender=sender, stop_event=stopped), 0)
        self.assertLess(time.monotonic() - started, 1)
        fake.stop.assert_called_once()
        self.assertEqual(len(sent), 2)
        helper = Path(__file__).resolve().parents[2] / "scripts/lib/gateway.sh"
        self.assertIn('timeout 10s tail --pid="$USAGE_METRICS_PID"', helper.read_text(encoding="utf-8"))
        self.assertLess(2 * receiver.EXPORT_BUDGET_S + 1, 10)


if __name__ == "__main__":
    unittest.main()