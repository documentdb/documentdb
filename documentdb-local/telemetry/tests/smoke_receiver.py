# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Single-container smoke capture. All HTTP stays on container loopback.

The host drives successful commands, a typed command error, and a failed login.
Observe actual gateway exports for two intervals, asserting only sanitized data.
"""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sys
import threading
import time
from urllib.parse import parse_qsl, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import receiver


def main():
    events = []
    lock = threading.Lock()
    last_event = time.monotonic()

    class Collector(BaseHTTPRequestHandler):
        def do_GET(self):
            nonlocal last_event
            if urlsplit(self.path).path == "/telemetry":
                event = dict(parse_qsl(urlsplit(self.path).query))
                with lock:
                    events.append(event)
                    last_event = time.monotonic()
            self.send_response(200)
            self.end_headers()

        def log_message(self, *_args):
            pass

    collector = ThreadingHTTPServer(("127.0.0.1", 4318), Collector)
    thread = threading.Thread(target=collector.serve_forever, daemon=True)
    thread.start()
    version = Path("/version.txt").read_text(encoding="utf-8").split()[0]
    started = time.monotonic()
    totals = {}
    try:
        while time.monotonic() - started < 240:
            with lock:
                observed = list(events)
                quiet = time.monotonic() - last_event
            operations = [event for event in observed if event.get("event") == "documentdb_local_operation_summary"]
            auth = [event for event in observed if event.get("event") == "documentdb_local_authentication_summary"]
            heartbeats = [event for event in observed if event.get("event") == "documentdb_local_metrics_heartbeat"]
            errors = [event for event in observed if event.get("event") == "documentdb_local_error_summary"]
            totals = {
                "completed": sum(int(event["completed_count"]) for event in operations),
                "failed": sum(int(event["failed_count"]) for event in operations),
                "auth_success": sum(int(event["success_count"]) for event in auth),
                "auth_failure": sum(int(event["failed_count"]) for event in auth),
                "received_exports": sum(int(event["received_exports"]) for event in heartbeats),
                "exact_errors": sum(int(event["error_count"]) for event in errors),
            }
            assert all(event["schema_version"] == "otel_v2" for event in operations + auth + errors + heartbeats)
            for event in operations:
                assert sum(int(event["error_" + bucket + "_count"]) for bucket in receiver.ERROR_BUCKETS) == int(event["failed_count"])
                assert int(event["failed_count"]) <= int(event["completed_count"])
                assert event["version"] == version
            # The namespace fixture must not survive decoding or enter HTTP.
            assert "usage_insights_smoke_canary" not in json.dumps(observed)
            if (time.monotonic() - started >= 125 and totals["received_exports"] >= 2
                    and quiet >= 2 and totals["exact_errors"] == totals["failed"]
                    and totals["completed"] > totals["failed"] > 0
                    and totals["auth_success"] > 0 and totals["auth_failure"] > 0):
                print(json.dumps({"smoke": "passed", **totals}), flush=True)
                return 0
            time.sleep(1)
        print(json.dumps({"smoke": "missing expected counters", **totals}), flush=True)
        return 1
    finally:
        collector.shutdown()
        collector.server_close()
        thread.join(timeout=2)


if __name__ == "__main__":
    raise SystemExit(main())