#!/usr/bin/env python3
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""
Group the known functional-test failures by likely cause.

* report — the nightly page: reviewed causes, what each would clear, past predictions
* groups — every group found in one run, with evidence, for finding new causes
* draft  — turn one or more groups into a cause entry for a person to complete

A group is a lead, not a verdict: only causes a person has marked "reviewed" or
"confirmed" in config/failure_causes.json reach the report.

Input is the directory holding one run's functional-test-results-<leg> artifacts.
No third-party dependencies.
"""

from __future__ import annotations

import argparse
import ast
import bisect
import collections
import datetime
import glob
import hashlib
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from functional_gate import _normalize_node_id  # noqa: E402

LEG_PREFIX = "functional-test-results-"
SUITE_ROOT = "docdb_functional_tests/documentdb_tests/"
PHASES = ("setup", "call", "teardown")
SHOWN = ("reviewed", "confirmed")
STATUSES = ("suggested", "declined") + SHOWN

ANSI = re.compile(r"\x1b\[[0-9;]*m")
FAILED_REQUEST = re.compile(
    r"(?P<time>\S+)\s+ERROR.*?activity_id=(?P<conn>[0-9a-f-]{26})\S* .*?error_source=(?P<source>\w+) "
    r"operation_name=\w+ error_message_internal=(?P<text>.*?) error_code=(?P<code>-?\d+)"
    r".*?error_file_name=(?P<file>\S+) error_file_line_num=(?P<line>\d+)")
BACKEND_LINE = re.compile(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3}")
STRING = r"""(?:'(?:\\.|[^'\\])*'|"(?:\\.|[^"\\])*")"""
TEST_DATABASE = re.compile(r"test_(gw\d+|master)_([0-9a-f]{8})_")

# Messages that mean "this feature is missing or switched off", not "this feature is wrong".
MISSING_FEATURE = re.compile(
    r"not (yet )?supported|is disabled|is currently unsupported|Command '\w+' not found"
    r"|stage name not recognized")
# The same, unless the test expected an error: then it probably sent a bad name on purpose.
UNKNOWN_NAME = re.compile(
    r"Unrecognized (group operator|expression format|window function)"
    r"|not recognized as a valid field|is an unrecognized field|encountered an unrecognized argument"
    r"|Unknown \$jsonSchema keyword")


# --- Reading a run -----------------------------------------------------------

def redact(text):
    """Connection errors quote the URI, password included."""
    return re.sub(r"(://)[^\s/]+@", r"\1***@", text)


def failure_message(test):
    """The failure text. A test blocked in setup carries it only there."""
    for phase in ("call", "setup"):
        message = ((test.get(phase) or {}).get("crash") or {}).get("message", "")
        if message:
            return redact(message)
    return ""


def result_of(test):
    """"passed", "failed", or "" when the run says nothing about the test's cause."""
    # A strict XPASS is reported as "failed", and so is a test whose worker crashed.
    if test["outcome"] in ("passed", "xpassed") or \
            "[XPASS(strict)]" in str((test.get("call") or {}).get("longrepr") or ""):
        return "passed"
    if test["outcome"] == "xfailed" and "ConnectionError: " not in failure_message(test):
        return "failed"
    return ""


def parse_message(message):
    """(kind, expected code, actual code) from the suite's assertion text."""
    kind = re.search(r"\[([A-Z_]+)\]", message)
    kind = kind.group(1) if kind else "OTHER"
    codes = re.findall(r"'code': (\d+)", message)
    if kind == "ERROR_MISMATCH" and len(codes) > 1:
        return kind, codes[0], codes[1]
    if kind == "UNEXPECTED_ERROR" and codes:
        return kind, "", codes[0]
    return kind, "", ""


def server_text(message):
    """The server's own error text, when the test printed it."""
    # An error mismatch prints the expected error first.
    message = message.split("Actual:\n", 1)[-1]
    # pprint wraps long strings as adjacent literals and may switch quote style between them.
    match = re.search(rf"'msg': ({STRING}(?:\s+{STRING})*)", message)
    if match:
        return ast.literal_eval(f"({match[1]})")
    match = re.search(r"(?:pymongo\.errors\.\w+|but got error): (.*?)(?:, full error|$)", message, re.S)
    return match[1] if match else ""


def _utc(stamp):
    return datetime.datetime.strptime(stamp, "%Y-%m-%d %H:%M:%S.%f").replace(tzinfo=datetime.timezone.utc).timestamp()


def read_log(path):
    """Failed requests per connection, and when each test's database first appears."""
    errors, first_seen, backend = collections.defaultdict(list), {}, collections.deque(maxlen=20)
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            stamp = BACKEND_LINE.match(line)
            if stamp and " ERROR:  " in line[:60]:
                backend.append((_utc(stamp[0]), line.split(" ERROR:  ", 1)[1].strip()))
            if "log_request_fail" in line:
                match = FAILED_REQUEST.match(ANSI.sub("", line))
                if match:
                    when = datetime.datetime.fromisoformat(match["time"].replace("Z", "+00:00")).timestamp()
                    text = match["text"]
                    if match["source"] == "Postgres":
                        # The gateway hides backend text. The backend logged it just before, but
                        # nothing ties the two lines together, so use it only if there is one candidate.
                        near = {said for at, said in backend if when - at < .005}
                        text = near.pop() if len(near) == 1 else ""
                    errors[match["conn"]].append(dict(when=when, code=match["code"], text=redact(text),
                                                      where=f"{match['file']}:{match['line']}"))
            elif stamp and ("test_gw" in line or "test_master_" in line):
                match = TEST_DATABASE.search(line)
                if match:
                    first_seen.setdefault(match.groups(), _utc(stamp[0]))
    return errors, first_seen


def _worker(test):
    for phase in PHASES:
        match = re.match(r"\[(gw\d+)\]", str((test.get(phase) or {}).get("longrepr") or ""))
        if match:
            return match[1]
    return "master"


def _test_windows(tests, first_seen):
    """When each test ran. Reports hold durations only, so clock times come from the
    test databases in the log, whose names carry a hash of the node ID."""
    by_worker, windows = collections.defaultdict(list), {}
    for test in tests:
        by_worker[_worker(test)].append(test)
    for worker, own in by_worker.items():
        clock, spans, starts, offsets = 0.0, [], [], []
        for test in own:
            took = sum((test.get(p) or {}).get("duration", 0) for p in PHASES)
            spans.append((clock, took, test))
            for prefix in ("", SUITE_ROOT, "documentdb_tests/"):
                digest = hashlib.sha256((prefix + test["nodeid"]).encode()).hexdigest()[:8]
                if (worker, digest) in first_seen:
                    starts.append(clock)
                    offsets.append(first_seen[(worker, digest)] - clock)
                    break
            clock += took
        if not starts:
            continue
        windows[worker] = []
        for start, took, test in spans:
            if not starts[0] <= start <= starts[-1]:
                continue  # The clock drifts past the last known database: no match beats a wrong one.
            i = bisect.bisect_right(starts, start) - 1
            near = offsets[max(i, 0)], offsets[min(i + 1, len(offsets) - 1)]
            windows[worker].append((start + min(near) - .02, start + took + max(near) + .02, test))
    return windows


def _words(text):
    return set(re.findall(r"[a-z]{4,}", text.lower()))


def locate_errors(tests, errors, first_seen):
    """Match each error-code failure to its log line: same worker, same code, same time.
    A line that fits several tests is given to none of them."""
    windows, owned = _test_windows(tests, first_seen), collections.defaultdict(list)
    codes = {t["nodeid"]: parse_message(failure_message(t))[2] for t in tests}
    for connection_errors in errors.values():
        # A connection belongs to one worker: the one whose tests expect the codes it logged.
        score = collections.Counter()
        for worker, spans in windows.items():
            begins = [s[0] for s in spans]
            for e in connection_errors:
                i = bisect.bisect_right(begins, e["when"])
                score[worker] += any(b <= e["when"] <= end and codes[t["nodeid"]] == e["code"]
                                     for b, end, t in spans[max(0, i - 4):i])
        if score and score.most_common(1)[0][1]:
            owned[score.most_common(1)[0][0]].extend(connection_errors)

    found = {}
    for worker, spans in windows.items():
        candidates = sorted(owned[worker], key=lambda e: e["when"])
        times = [e["when"] for e in candidates]
        for begin, end, test in spans:
            code = codes[test["nodeid"]]
            hits = [e for e in candidates[bisect.bisect_left(times, begin):bisect.bisect_right(times, end)]
                    if code and e["code"] == code]
            if hits:
                said = _words(failure_message(test))
                found[test["nodeid"]] = min(
                    hits, key=lambda e: (-len(_words(e["text"]) & said), abs(e["when"] - (begin + end) / 2)))
    claims = collections.Counter(id(e) for e in found.values())
    return {nodeid: e for nodeid, e in found.items() if claims[id(e)] == 1}


def load_run(results_dir, with_logs=True):
    """{node ID: row} for one run. A leg without a readable report is left out."""
    rows = {}
    for path in sorted(glob.glob(os.path.join(glob.escape(results_dir), LEG_PREFIX + "*", "report.json"))):
        try:
            with open(path, encoding="utf-8") as f:
                tests = json.load(f)["tests"]
        except (ValueError, KeyError):
            print(f"skipping unreadable {path}", file=sys.stderr)
            continue
        log = os.path.join(os.path.dirname(path), "postgres.log")
        found = locate_errors(tests, *read_log(log)) if with_logs and os.path.exists(log) else {}
        for test in tests:
            message = failure_message(test)
            kind, expected, actual = parse_message(message)
            error = found.get(test["nodeid"], {})
            rows[_normalize_node_id(test["nodeid"])] = dict(
                result=result_of(test), kind=kind, expected=expected, actual=actual, message=message,
                where=error.get("where", ""), text=server_text(message) or error.get("text", ""))
    if not rows:
        raise SystemExit(f"no test results in {LEG_PREFIX}*/report.json under {results_dir}")
    return rows


def read_list(path):
    with open(path, encoding="utf-8") as f:
        lines = [line.strip() for line in f]
    return {_normalize_node_id(line) for line in lines if line and not line.startswith("#")}


# --- Grouping ----------------------------------------------------------------

def template(text):
    """An error text without the values that differ between tests."""
    text = re.sub(r"^Error in specification \{.*?\}:", "", text, flags=re.S)
    text = re.sub(r"(element type:?) .*", r"\1", text, flags=re.S)
    text = re.sub(r"(incorrect|wrong) type .*", r"\1 type", text, flags=re.S)
    text = re.sub(r"but (was given|got|received|encountered|instead).*", "", text, flags=re.S)
    return re.sub(r"(?<![\w$])[+-]?\d+(\.\d+)?(?!\w)", "N", text)[:120].strip()


def _value_gap(want, got):
    if isinstance(want, float) and type(got) is int and want == got:
        return "integer, not double"
    return "different value"


def response_gaps(message):
    """How a response differs from the expected one, e.g. {'ok: integer, not double'}."""
    gaps = set()
    if "[PROPERTY_MISMATCH]" in message:
        for field, rest in re.findall(r"^\s+expected '([^']+)' (.*)$", message, re.M):
            field = re.sub(r"\.\d+", ".N", field)
            values = re.match(r"== (\S+), got (\S+)$", rest)
            if "missing" in rest or rest.startswith("to exist"):
                gaps.add(f"{field}: missing")
            elif rest.startswith("to be absent"):
                gaps.add(f"{field}: unexpected")
            else:
                try:
                    gaps.add(f"{field}: {_value_gap(*map(ast.literal_eval, values.groups()))}")
                except (AttributeError, SyntaxError, ValueError):
                    gaps.add(f"{field}: different value")
        return gaps
    blocks = re.search(r"Expected:\n(.*?)\n\s*Actual:\n(.*?)\n\s*\nassert", message, re.S)
    try:
        want, got = (ast.literal_eval(re.sub(r"^  ", "", b, flags=re.M).strip()) for b in blocks.groups())
    except (AttributeError, SyntaxError, ValueError):
        return gaps
    if isinstance(want, dict) and isinstance(got, dict):
        for field in want.keys() | got.keys():
            if field not in got:
                gaps.add(f"{field}: missing")
            elif field not in want:
                gaps.add(f"{field}: unexpected")
            elif want[field] != got[field] or type(want[field]) is not type(got[field]):
                gaps.add(f"{field}: {_value_gap(want[field], got[field])}")
    return gaps


def folder_of(nodeid):
    return nodeid.split("::")[0].split("/")[-2]


def group_key(nodeid, row):
    """(rule, key); the first rule that applies wins, from most to least reliable."""
    if MISSING_FEATURE.search(row["text"]) or \
            (row["kind"] != "ERROR_MISMATCH" and UNKNOWN_NAME.search(row["text"])):
        return "missing feature", template(row["text"])
    if row["where"] and not row["where"].startswith("not_found"):
        if row["where"].split(":")[0].endswith(".h"):
            # A shared helper: one line serves many unrelated fields.
            field = re.search(r"'([\w.$]+)'", row["text"])
            return "source line", f"{row['where']} {field[1] if field else template(row['text'])}"
        return "source line", row["where"]
    if row["where"] and row["text"]:
        return "log text", template(row["text"])
    gaps = response_gaps(row["message"])
    if gaps and not any(g.endswith("different value") for g in gaps):
        return "response", ", ".join(sorted(gaps))
    return "guess", f"{folder_of(nodeid)} {row['kind']} {row['expected']}>{row['actual']}"


def build_groups(rows, known):
    """Largest first. Tests without any failure text are left out."""
    groups = {}
    for nodeid in sorted(known):
        row = rows.get(nodeid)
        if row and row["message"] and row["result"] == "failed":
            rule, key = group_key(nodeid, row)
            groups.setdefault((rule, key), []).append(nodeid)
    return [dict(id=hashlib.sha256(f"{rule}|{key}".encode()).hexdigest()[:8], rule=rule, key=key, tests=tests)
            for (rule, key), tests in sorted(groups.items(), key=lambda g: (-len(g[1]), g[0]))]


# --- Causes and the report ---------------------------------------------------

def load_causes(path):
    with open(path, encoding="utf-8") as f:
        causes = json.load(f)
    owner = {}
    for cause in causes:
        if cause["status"] not in STATUSES:
            raise SystemExit(f"{cause['title']}: status must be one of {', '.join(STATUSES)}")
        cause["tests"] = [_normalize_node_id(nodeid) for nodeid in cause["tests"]]
        for nodeid in cause["tests"]:
            if nodeid in owner:
                raise SystemExit(f"{nodeid} is in both '{owner[nodeid]}' and '{cause['title']}'")
            owner[nodeid] = cause["title"]
    return causes


def progress(cause, rows, known):
    """Split a cause's tests into (still failing, now passing, no result in this run)."""
    split = {"failed": [], "passed": [], "": []}
    for nodeid in cause["tests"]:
        result = rows.get(nodeid, {}).get("result", "")
        if result == "passed" or nodeid in known:
            split[result].append(nodeid)
    return split["failed"], split["passed"], split[""]


def render_report(rows, known, causes, sha="", previous_sha="", top=10):
    lines = ["# What to fix next", ""]
    if sha and sha == previous_sha:
        lines += ["No code change since the previous nightly run.", ""]
    lines += [f"{len(known):,} known failures{f' at {sha[:8]}' if sha else ''}. "
              "Counts are predictions until a fix lands.", ""]
    shown = [(c, *progress(c, rows, known)) for c in causes if c["status"] in SHOWN]
    todo = sorted((s for s in shown if s[1] or s[3]), key=lambda s: -len(s[1] + s[3]))
    for i, (cause, failing, _, unseen) in enumerate(todo[:top], 1):
        lines += [f"## {i}. {cause['title']}", "",
                  f"- **Should clear:** {len(failing)} tests"
                  + (f", plus {len(unseen)} with no result in this run" if unseen else ""),
                  f"- **Where:** {cause['where']}",
                  f"- **Problem:** {cause['problem']}",
                  f"- **Fix:** {cause['fix']}",
                  f"- **Effort:** {cause['effort']}",
                  f"- **Watch out:** {cause['risk']}",
                  f"- **Status:** {cause['status']}" + (f", fix in {cause['pr']}" if cause.get("pr") else ""),
                  f"- **Example:** `{(failing or unseen)[0]}`", ""]
    if not todo:
        lines += ["No reviewed causes are open.", ""]
    done = [s for s in shown if s[2]]
    if done:
        lines += ["## Past predictions", "", "| Cause | Predicted | Passing now |", "|---|---|---|"]
        for cause, _, passing, _ in done:
            title = cause["title"].replace("|", "\\|")
            lines.append(f"| {title} | {len(cause['tests'])} | {len(passing)} |")
        lines.append("")
    return "\n".join(lines)


def write_json(path, data):
    """Replace the file only once the new one is complete."""
    with open(path + ".tmp", "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, indent=1)
        f.write("\n")
    os.replace(path + ".tmp", path)


def cmd_report(args):
    page = render_report(load_run(args.results, with_logs=False), read_list(args.failing),
                         load_causes(args.causes), args.sha, args.previous_sha)
    with open(args.out, "a", encoding="utf-8") as f:
        f.write(page)


def cmd_groups(args):
    rows, known = load_run(args.results), read_list(args.failing)
    groups = build_groups(rows, known)
    for g in groups:
        g["evidence"] = [{k: rows[n][k][:2000] for k in ("where", "text", "message")} for n in g["tests"][:5]]
    write_json(args.out, groups)
    for g in groups[:args.top]:
        print(f"{g['id']}  {len(g['tests']):5}  {g['rule']:15}  {g['key']}")
    unseen = sum(1 for n in known if not rows.get(n, {}).get("result"))
    print(f"{unseen} of {len(known)} known failures have no usable result in this run", file=sys.stderr)


def cmd_draft(args):
    with open(args.groups, encoding="utf-8") as f:
        groups = {g["id"]: g for g in json.load(f)}
    missing = [i for i in args.id if i not in groups]
    if missing:
        raise SystemExit(f"no such group: {', '.join(missing)}")
    causes = load_causes(args.causes)
    taken = {n for c in causes for n in c["tests"]}
    tests = sorted({n for i in args.id for n in groups[i]["tests"]} - taken)
    if not tests:
        raise SystemExit("every test in these groups already belongs to a cause")
    causes.append(dict(title=args.title, status="suggested", where="", problem="", fix="", effort="", risk="",
                       tests=tests))
    write_json(args.causes, causes)
    print(f"added '{args.title}' with {len(tests)} tests as suggested")


def main():
    parser = argparse.ArgumentParser(description="Group known functional-test failures by likely cause")
    commands = parser.add_subparsers(dest="command", required=True)

    report = commands.add_parser("report", help="Append the 'what to fix next' page to a file")
    report.add_argument("--results", required=True, help="Directory of functional-test-results-<leg> artifacts")
    report.add_argument("--failing", required=True, help="Known-failure list")
    report.add_argument("--causes", required=True, help="Path to failure_causes.json")
    report.add_argument("--sha", default="", help="Commit the run tested")
    report.add_argument("--previous-sha", default="", help="Commit the previous nightly run tested")
    report.add_argument("--out", required=True, help="Markdown file to append to")
    report.set_defaults(run=cmd_report)

    groups = commands.add_parser("groups", help="Write every group with evidence and print the largest")
    groups.add_argument("--results", required=True, help="Directory of functional-test-results-<leg> artifacts")
    groups.add_argument("--failing", required=True, help="Known-failure list")
    groups.add_argument("--out", required=True, help="JSON file to write")
    groups.add_argument("--top", type=int, default=30, help="How many groups to print (default: 30)")
    groups.set_defaults(run=cmd_groups)

    draft = commands.add_parser("draft", help="Add groups to failure_causes.json as one suggested cause")
    draft.add_argument("--groups", required=True, help="JSON file written by the groups command")
    draft.add_argument("--id", required=True, nargs="+", help="Group ID(s) that share one cause")
    draft.add_argument("--title", required=True, help="Short name for the cause")
    draft.add_argument("--causes", required=True, help="Path to failure_causes.json")
    draft.set_defaults(run=cmd_draft)

    args = parser.parse_args()
    # A Windows console may not be able to print every title or error text.
    sys.stdout.reconfigure(errors="replace")
    args.run(args)


if __name__ == "__main__":
    main()
