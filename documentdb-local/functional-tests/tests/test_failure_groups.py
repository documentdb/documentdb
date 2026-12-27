# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Tests for failure_groups.py — grouping known failures and rendering the report."""

import hashlib
import json
import os
import subprocess
import sys

import pytest

TOOLS = os.path.join(os.path.dirname(__file__), "..", "tools")
sys.path.insert(0, TOOLS)

import failure_groups as fg  # noqa: E402

CONFIG = os.path.join(os.path.dirname(__file__), "..", "config")
CONNECTION = "0123456789abcdef-012345678"


def mismatch(expected, actual):
    return (f"AssertionError: [ERROR_MISMATCH] desc\n  \n  Expected:\n  {{'code': {expected}}}\n  \n"
            f"  Actual:\n  {{'code': {actual}}}\n  \nassert False")


def result(expected, actual):
    return f"AssertionError: [RESULT_MISMATCH] desc\n  \n  Expected:\n  {expected}\n  \n  Actual:\n  {actual}\n  \nassert False"


def row(message="", result="failed", where="", text=""):
    kind, expected, actual = fg.parse_message(message)
    return dict(result=result, kind=kind, expected=expected, actual=actual, message=message, where=where,
                text=fg.server_text(message) or text)


def cause(tests, **kw):
    return dict(dict(title="T", status="reviewed", where="w", problem="p", fix="f", effort="small", risk="r",
                     tests=tests), **kw)


def write_leg(root, tests, log="", leg="p0"):
    folder = root / (fg.LEG_PREFIX + leg)
    folder.mkdir(parents=True)
    (folder / "report.json").write_text(json.dumps({"tests": tests}))
    (folder / "postgres.log").write_text(log)


def report_test(nodeid, message, outcome="xfailed", duration=1.0):
    return {"nodeid": nodeid, "outcome": outcome,
            "setup": {"duration": 0.0, "longrepr": "[gw0] linux"},
            "call": {"duration": duration, "crash": {"message": message}}}


def database_line(nodeid, second):
    digest = hashlib.sha256(nodeid.encode()).hexdigest()[:8]
    return f"2026-01-01 00:00:{second:02d}.000 UTC [1] LOG:  statement for test_gw0_{digest}_x\n"


def failed_request(second, code, file, line, text="no text", source="Gateway"):
    return (f"\x1b[2m2026-01-01T00:00:{second:02d}.500000Z\x1b[0m ERROR log_request_fail activity_id={CONNECTION}-1 x "
            f"error_source={source} operation_name=aggregate error_message_internal={text} error_code={code} "
            f"error_file_name={file} error_file_line_num={line}\n")


class TestParsing:
    def test_error_mismatch_has_both_codes(self):
        assert fg.parse_message(mismatch(40517, 40533)) == ("ERROR_MISMATCH", "40517", "40533")

    def test_unexpected_error_has_the_actual_code_and_text(self):
        message = "AssertionError: [UNEXPECTED_ERROR] x\n{'code': 59, 'msg': \"Command 'top' not found.\"}"
        assert fg.parse_message(message) == ("UNEXPECTED_ERROR", "", "59")
        assert fg.server_text(message) == "Command 'top' not found."

    def test_wrapped_text_with_mixed_quotes_is_joined(self):
        message = "[UNEXPECTED_ERROR] x\n{'code': 115,\n 'msg': 'Enable it to use '\n        \"'create.collation'.\"}"
        assert fg.server_text(message) == "Enable it to use 'create.collation'."

    def test_template_drops_the_index_spec(self):
        assert fg.template('Error in specification { "key" : { "a" : 1 }, "name" : "x" }:Bad index') == "Bad index"

    def test_expected_error_is_not_taken_for_the_actual_one(self):
        message = "[ERROR_MISMATCH] x\nExpected:\n{'code': 18, 'msg': 'want'}\n\nActual:\n{'code': 115, 'msg': 'got'}"
        assert fg.server_text(message) == "got"

    def test_passwords_are_redacted(self):
        message = "ConnectionError: Cannot connect to x at mongodb://u:p@ss@host:1/?tls=true"
        assert fg.failure_message({"setup": {"crash": {"message": message}}}) == \
            "ConnectionError: Cannot connect to x at mongodb://***@host:1/?tls=true"

    def test_template_keeps_digits_in_names(self):
        assert fg.template("filemd5 needs 2dsphere, not 12 of -3.5") == "filemd5 needs 2dsphere, not N of N"

    def test_failure_in_setup_is_read(self):
        assert fg.failure_message({"setup": {"crash": {"message": "boom"}}}) == "boom"

    def test_template_drops_values_but_keeps_the_field(self):
        a = fg.template("The BSON field 'x' has an incorrect type 'int'; expected 'string'")
        assert a == fg.template("The BSON field 'x' has an incorrect type 'bool'; expected 'string'")
        assert a != fg.template("The BSON field 'y' has an incorrect type 'int'; expected 'string'")


class TestResponseGaps:
    def test_integer_ok_is_named(self):
        assert fg.response_gaps(result("{'ok': 1.0}", "{'ok': 1}")) == {"ok: integer, not double"}

    def test_missing_and_unexpected_fields(self):
        assert fg.response_gaps(result("{'a': 1}", "{'b': 1}")) == {"a: missing", "b: unexpected"}

    def test_property_lines(self):
        message = ("AssertionError: [PROPERTY_MISMATCH] d\n  expected 'ok' == 1.0, got 1\n"
                   "  expected 'c.0.n' to exist\n  expected 'z' to be absent, got None")
        assert fg.response_gaps(message) == {"ok: integer, not double", "c.N.n: missing", "z: unexpected"}

    def test_unparseable_response_yields_nothing(self):
        assert fg.response_gaps(result("{'a': ObjectId('1')}", "{}")) == set()


class TestGroupKey:
    NODE = "compatibility/tests/core/year/test_y.py::t[a]"

    def test_missing_feature_wins_over_source_line(self):
        r = row(mismatch(14, 115), where="a.c:1", text="Capped collections not supported yet")
        assert fg.group_key(self.NODE, r)[0] == "missing feature"

    def test_bad_name_sent_on_purpose_is_not_a_missing_feature(self):
        text = "Unrecognized expression format: $unknownOp"
        assert fg.group_key(self.NODE, row(mismatch(168, 31325), text=text))[0] != "missing feature"
        assert fg.group_key(self.NODE, row("[UNEXPECTED_ERROR] x", text=text))[0] == "missing feature"

    def test_source_line_ignores_different_expected_codes(self):
        keys = {fg.group_key(self.NODE, row(mismatch(code, 14), where="a.c:1", text="bad")) for code in (2, 9)}
        assert keys == {("source line", "a.c:1")}

    def test_shared_header_is_split_by_field(self):
        keys = {fg.group_key(self.NODE, row(mismatch(2, 14), where="parse_error.h:24", text=f"field '{f}' bad"))
                for f in ("hint", "let")}
        assert len(keys) == 2

    def test_different_values_are_only_a_guess(self):
        assert fg.group_key(self.NODE, row(result("{'a': 1}", "{'a': 2}")))[0] == "guess"


class TestLocateErrors:
    A, B = "compatibility/tests/d/test_a.py::t[1]", "compatibility/tests/d/test_b.py::t[1]"

    def load(self, tmp_path, log):
        write_leg(tmp_path, [report_test(self.A, mismatch(1, 14)), report_test(self.B, mismatch(1, 14))], log)
        return fg.load_run(str(tmp_path))

    def test_each_test_gets_the_error_from_its_own_window(self, tmp_path):
        rows = self.load(tmp_path, database_line(self.A, 10) + failed_request(10, 14, "a.c", 1)
                         + database_line(self.B, 11) + failed_request(11, 14, "b.c", 2))
        assert (rows[self.A]["where"], rows[self.B]["where"]) == ("a.c:1", "b.c:2")

    def test_other_codes_are_not_matched(self, tmp_path):
        rows = self.load(tmp_path, database_line(self.A, 10) + failed_request(10, 99, "a.c", 1))
        assert rows[self.A]["where"] == ""

    def test_backend_error_text_comes_from_the_backend_line(self, tmp_path):
        rows = self.load(tmp_path, database_line(self.A, 10) + "2026-01-01 00:00:10.499 UTC [2] ERROR:  real text\n"
                         + failed_request(10, 14, "a.c", 1, source="Postgres"))
        assert rows[self.A]["text"] == "real text"

    def test_no_match_after_the_last_known_database(self, tmp_path):
        rows = self.load(tmp_path, database_line(self.A, 10) + failed_request(11, 14, "b.c", 2))
        assert rows[self.B]["where"] == ""

    def test_strict_xpass_passed_but_a_crashed_worker_did_not(self, tmp_path):
        xpass = {"nodeid": self.A, "outcome": "failed", "call": {"longrepr": "[XPASS(strict)] Known failure"}}
        crash = {"nodeid": self.B, "outcome": "failed", "???": {"longrepr": "worker 'gw0' crashed"}}
        write_leg(tmp_path, [xpass, crash])
        rows = fg.load_run(str(tmp_path))
        assert (rows[self.A]["result"], rows[self.B]["result"]) == ("passed", "")

    def test_skip_and_lost_connection_say_nothing(self, tmp_path):
        lost = {"nodeid": self.A, "outcome": "xfailed",
                "setup": {"crash": {"message": "ConnectionError: Cannot connect to documentdb"}}}
        write_leg(tmp_path, [lost, {"nodeid": self.B, "outcome": "skipped"}])
        assert {r["result"] for r in fg.load_run(str(tmp_path)).values()} == {""}

    def test_a_line_that_fits_two_tests_is_given_to_neither(self, tmp_path):
        both = [report_test(n, mismatch(1, 14), duration=.001) for n in (self.A, self.B)]
        log = database_line(self.A, 10) + failed_request(10, 14, "a.c", 1).replace("10.5", "10.0")
        write_leg(tmp_path / "one", both, log)
        write_leg(tmp_path / "two", both, log + database_line(self.B, 10))
        assert fg.load_run(str(tmp_path / "one"))[self.A]["where"] == "a.c:1"
        assert {r["where"] for r in fg.load_run(str(tmp_path / "two")).values()} == {""}

    def test_ambiguous_backend_text_is_dropped(self, tmp_path):
        rows = self.load(tmp_path, database_line(self.A, 10) + "2026-01-01 00:00:10.499 UTC [2] ERROR:  one\n"
                         "2026-01-01 00:00:10.499 UTC [3] ERROR:  two\n"
                         + failed_request(10, 14, "a.c", 1, source="Postgres"))
        assert (rows[self.A]["where"], rows[self.A]["text"]) == ("a.c:1", "")

    def test_results_path_is_not_a_pattern(self, tmp_path):
        write_leg(tmp_path / "run 1", [report_test(self.A, "x")])
        with pytest.raises(SystemExit):
            fg.load_run(str(tmp_path / "run [12]"))

    def test_unreadable_leg_does_not_stop_the_others(self, tmp_path):
        write_leg(tmp_path, [report_test(self.A, "x")])
        write_leg(tmp_path, [], leg="p1")
        (tmp_path / (fg.LEG_PREFIX + "p1") / "report.json").write_text('{"tests": [')
        assert list(fg.load_run(str(tmp_path))) == [self.A]

    def test_no_results_is_an_error(self, tmp_path):
        with pytest.raises(SystemExit):
            fg.load_run(str(tmp_path))


class TestCausesAndReport:
    def write(self, tmp_path, causes):
        path = tmp_path / "causes.json"
        path.write_text(json.dumps(causes))
        return str(path)

    def test_a_test_cannot_be_counted_twice(self, tmp_path):
        with pytest.raises(SystemExit, match="is in both"):
            fg.load_causes(self.write(tmp_path, [cause(["a"]), cause(["a"], title="U")]))

    def test_unknown_status_is_rejected(self, tmp_path):
        with pytest.raises(SystemExit, match="status must be"):
            fg.load_causes(self.write(tmp_path, [cause(["a"], status="reviewd")]))

    @pytest.mark.parametrize("status,shown", [("suggested", False), ("declined", False),
                                              ("reviewed", True), ("confirmed", True)])
    def test_only_approved_causes_are_shown(self, status, shown):
        page = fg.render_report({"d/a": row("x")}, {"d/a"}, [cause(["d/a"], title="Mine", status=status)])
        assert ("Mine" in page) is shown

    def test_progress_splits_by_result(self):
        rows = {"a": row(result="passed"), "b": row(), "c": row(result=""), "unlisted": row()}
        assert fg.progress(cause(["a", "b", "c", "gone", "unlisted"]), rows, {"b", "c", "gone"}) == \
            (["b"], ["a"], ["c", "gone"])

    def test_cleared_cause_moves_to_past_predictions(self):
        page = fg.render_report({"a": row(result="passed")}, set(), [cause(["a"], title="A | B")])
        assert "| A \\| B | 1 | 1 |" in page and "## 1." not in page

    def test_missing_results_are_counted_per_cause(self):
        page = fg.render_report({"d/a": row("x")}, {"d/a", "d/b"}, [cause(["d/a", "d/b"])])
        assert "1 tests, plus 1 with no result in this run" in page

    def test_automatic_groups_stay_out_of_the_report(self):
        rows = {"d/a": row(text="Command 'top' not found.")}
        assert "top" not in fg.render_report(rows, {"d/a"}, [])

    def test_failed_write_keeps_the_old_file(self, tmp_path):
        path = self.write(tmp_path, [])
        with pytest.raises(TypeError):
            fg.write_json(path, [object()])
        assert fg.load_causes(path) == []

    def test_same_commit_is_called_out(self):
        assert "No code change" in fg.render_report({}, set(), [], sha="abc", previous_sha="abc")
        assert "No code change" not in fg.render_report({}, set(), [], sha="abc", previous_sha="")

    def test_checked_in_causes_are_valid(self):
        assert fg.load_causes(os.path.join(CONFIG, "failure_causes.json"))


class TestCommandLine:
    def run(self, *args):
        return subprocess.run([sys.executable, os.path.join(TOOLS, "failure_groups.py"), *map(str, args)],
                              capture_output=True, text=True, check=True).stdout

    def test_groups_then_draft_then_report(self, tmp_path):
        node = "compatibility/tests/c/collMod/test_a.py::t[1]"
        write_leg(tmp_path / "run", [report_test(node, result("{'ok': 1.0}", "{'ok': 1}"))])
        failing, causes, groups, page = (tmp_path / n for n in ("list.txt", "causes.json", "groups.json", "page.md"))
        failing.write_text(f"# comment\n{fg.SUITE_ROOT}{node}\n")
        causes.write_text("[]")
        self.run("groups", "--results", tmp_path / "run", "--failing", failing, "--out", groups)
        group = json.loads(groups.read_text())[0]
        assert (group["rule"], group["tests"]) == ("response", [node])
        self.run("draft", "--groups", groups, "--id", group["id"], "--title", "ok type", "--causes", causes)
        entry = json.loads(causes.read_text())[0]
        assert (entry["status"], entry["tests"]) == ("suggested", [node])
        self.run("report", "--results", tmp_path / "run", "--failing", failing, "--causes", causes, "--out", page)
        assert "No reviewed causes are open." in page.read_text()
