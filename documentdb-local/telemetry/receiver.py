# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Opt-out, loopback-only bridge for existing single-gateway OTLP counters.

This observes only reported DELTA counters, not every request or embedded write
error. Authentication outcomes are separate from operation errors. No request
attributes, source identities, or raw exception messages are persisted or logged.
Run as a script, or use create_receiver(port=0) for loopback integration tests.
"""

from concurrent.futures import ThreadPoolExecutor, wait
from dataclasses import dataclass
import ipaddress
import json
import os
import re
import signal
import stat
import subprocess
import threading
import time
from urllib.parse import unquote, urlencode, urlsplit

try:
    from .aggregation import (
        Aggregator, AUTHENTICATION_METRIC, ERROR_BUCKETS, ERROR_TYPES, MAX_BATCH_POINTS,
        MAX_COUNT, OPERATIONS, OPERATIONS_METRIC,
    )
except ImportError:
    from aggregation import (
        Aggregator, AUTHENTICATION_METRIC, ERROR_BUCKETS, ERROR_TYPES, MAX_BATCH_POINTS,
        MAX_COUNT, OPERATIONS, OPERATIONS_METRIC,
    )


DEFAULT_ENDPOINT = "https://documentdb.gateway.scarf.sh/telemetry"
DEFAULT_METADATA_FILE = "/run/documentdb-usage/source.json"
MAX_RECEIVE_BYTES = 4 * 1024 * 1024
MAX_METADATA_BYTES = 2048
EXPORT_BUDGET_S = 3.0
EXPORT_WORKERS = 10
# Nine operation families, one auth summary, fixed error vocabulary and heartbeat.
MAX_EXPORT_EVENTS = len(OPERATIONS) + 1 + len(ERROR_TYPES) + 1
# The companion gateway configuration supplies ExportIntervalMs=60000.
COLLECTION_INTERVAL_S = 60
_TRUE = frozenset(("true", "1", "yes", "y", "on", "enable", "enabled"))
_FALSE = frozenset(("false", "0", "no", "n", "off", "disable", "disabled"))
_VERSION = re.compile(r"v?[0-9][A-Za-z0-9._+\-]{0,63}\Z", re.ASCII)
_PLATFORMS = frozenset(("linux", "darwin", "windows", "freebsd"))
_ARCHES = frozenset((
    "x86_64", "amd64", "aarch64", "arm64", "armv7l", "armv6l",
    "i386", "i686", "ppc64le", "s390x", "riscv64",
))
_OPERATION_ATTRS = frozenset(("db.operation.name", "error.type"))
_AUTH_ATTRS = frozenset(("docdb.authentication.outcome",))
_COMMON_FIELDS = frozenset((
    "event", "schema_version", "version", "platform", "arch", "db_system",
    "window_start", "window_duration_s",
))
_EVENT_FIELDS = {
    "documentdb_local_operation_summary": frozenset((
        "operation", "completed_count", "failed_count",
    )) | frozenset("error_" + bucket + "_count" for bucket in ERROR_BUCKETS),
    "documentdb_local_authentication_summary": frozenset(("success_count", "failed_count")),
    "documentdb_local_error_summary": frozenset(("error_type", "error_count")),
    "documentdb_local_metrics_heartbeat": frozenset((
        "received_exports", "rejected_points", "duplicate_points",
        "last_received_age_s", "collection_interval_s",
        "delivery_failed_events", "delivery_dropped_events",
    )),
}


def parse_boolish(value):
    """Match the settings shell parser, including its no-whitespace policy."""
    if not isinstance(value, str):
        return None
    value = value.lower()
    if value in _TRUE:
        return True
    if value in _FALSE:
        return False
    return None


def telemetry_enabled(env):
    if parse_boolish(env.get("DOCUMENTDB_ERROR_TELEMETRY", "true")) is not True:
        return False
    for key in ("NO_ANALYTICS", "DO_NOT_TRACK"):
        if key in env and parse_boolish(env[key]) is not False:
            return False
    if any(env.get(key, "") for key in ("CI", "GITHUB_ACTIONS", "TF_BUILD")):
        return False
    return parse_boolish(env.get("DOCUMENTDB_USAGE_TELEMETRY") or "true") is True


def export_interval(env):
    value = env.get("DOCUMENTDB_ERROR_TELEMETRY_INTERVAL_S")
    if value is None:
        value = env.get("DOCUMENTDB_USAGE_TELEMETRY_INTERVAL_S", "3600")
    if not isinstance(value, str) or not re.fullmatch(r"[0-9]{1,10}", value):
        return 3600
    return min(86400, max(60, int(value)))


def sanitize_metadata(value):
    """Only helper-supplied, bounded release/platform tokens are trusted."""
    if not isinstance(value, dict) or type(value.get("active")) is not bool:
        return None
    version = value.get("version")
    platform = value.get("platform")
    arch = value.get("arch")
    if not isinstance(version, str) or (version != "unknown" and not _VERSION.fullmatch(version)):
        return None
    if not isinstance(platform, str) or (platform != "unknown" and platform not in _PLATFORMS):
        return None
    if not isinstance(arch, str) or (arch != "unknown" and arch not in _ARCHES):
        return None
    return {"active": value["active"], "version": version, "platform": platform, "arch": arch}


@dataclass(frozen=True)
class SourceSnapshot:
    """Generation is local-only; it is never hashed into or added to an event."""

    generation: tuple
    metadata: dict


def _file_identity(info):
    return (info.st_dev, info.st_ino, info.st_mtime_ns, info.st_ctime_ns, info.st_size)


def _unique_json_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("invalid metadata")
        result[key] = value
    return result


def read_source(path=DEFAULT_METADATA_FILE):
    """Read at most 2048 bytes from a regular, non-symlink helper file.

    Nonblocking open prevents a replaced FIFO from stalling an RPC. Identity
    checks detect replacement or concurrent modification; uncertainty disables
    collection until the next successful read. No file contents are logged.
    """
    try:
        before = os.stat(path, follow_symlinks=False)
        if not stat.S_ISREG(before.st_mode) or not 0 < before.st_size <= MAX_METADATA_BYTES:
            return None
        flags = os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC
        with os.fdopen(os.open(path, flags), "rb") as source:
            opened = os.fstat(source.fileno())
            if _file_identity(before) != _file_identity(opened):
                return None
            data = source.read(MAX_METADATA_BYTES)
            after = os.fstat(source.fileno())
        current = os.stat(path, follow_symlinks=False)
        if (_file_identity(opened) != _file_identity(after)
                or _file_identity(after) != _file_identity(current)
                or len(data) != after.st_size):
            return None
        metadata = sanitize_metadata(json.loads(data, object_pairs_hook=_unique_json_object))
        return SourceSnapshot(_file_identity(after), metadata) if metadata else None
    except (OSError, ValueError, TypeError, RecursionError, AttributeError):
        return None


def validate_endpoint(endpoint):
    """HTTPS, or literal loopback HTTP for tests. Never resolve a test hostname."""
    if not isinstance(endpoint, str) or len(endpoint) > 2048:
        raise ValueError("invalid endpoint")
    decoded = unquote(endpoint)
    if any(ord(char) <= 32 or ord(char) >= 127 for char in endpoint + decoded):
        raise ValueError("invalid endpoint")
    if any(char in endpoint for char in ("\\", "?", "#")):
        raise ValueError("invalid endpoint")
    parts = urlsplit(endpoint)
    if (parts.scheme not in ("https", "http") or not parts.hostname
            or parts.username is not None or parts.password is not None
            or parts.query or parts.fragment):
        raise ValueError("invalid endpoint")
    if parts.port is not None and not 0 < parts.port <= 65535:
        raise ValueError("invalid endpoint")
    try:
        address = ipaddress.ip_address(parts.hostname)
    except ValueError:
        address = None
        if not re.fullmatch(r"[A-Za-z0-9](?:[A-Za-z0-9.\-]{0,251}[A-Za-z0-9])?", parts.hostname):
            raise ValueError("invalid endpoint") from None
    if parts.scheme == "http" and (address is None or not address.is_loopback):
        raise ValueError("invalid endpoint")
    return endpoint


def event_url(endpoint, event):
    """Reconstruct the exact schema, never forward an arbitrary caller mapping."""
    endpoint = validate_endpoint(endpoint)
    if not isinstance(event, dict) or not isinstance(event.get("event"), str):
        raise ValueError("invalid event")
    fields = _EVENT_FIELDS.get(event["event"])
    if fields is None or set(event) != _COMMON_FIELDS | fields:
        raise ValueError("invalid event")
    if any(not isinstance(value, str) for value in event.values()):
        raise ValueError("invalid event")
    if sanitize_metadata(dict(active=True, version=event["version"],
                              platform=event["platform"], arch=event["arch"])) is None:
        raise ValueError("invalid event")
    if event["schema_version"] != "otel_v2" or event["db_system"] != "documentdb":
        raise ValueError("invalid event")
    if "operation" in fields and event["operation"] not in OPERATIONS:
        raise ValueError("invalid event")
    if "error_type" in fields and event["error_type"] not in ERROR_TYPES:
        raise ValueError("invalid event")
    for key in (fields | {"window_start", "window_duration_s"}) - {"operation", "error_type"}:
        value = event[key]
        if key == "last_received_age_s" and value == "unknown":
            continue
        if not re.fullmatch(r"[0-9]{1,19}", value) or int(value) > MAX_COUNT:
            raise ValueError("invalid event")
    if "error_count" in fields and int(event["error_count"]) == 0:
        raise ValueError("invalid event")
    if "collection_interval_s" in fields and event["collection_interval_s"] != str(COLLECTION_INTERVAL_S):
        raise ValueError("invalid event")
    # Explicit construction and deterministic order make the outgoing boundary auditable.
    params = {key: event[key] for key in sorted(_COMMON_FIELDS | fields)}
    url = endpoint + "?" + urlencode(params)
    if len(url.encode("ascii")) > 4096:
        raise ValueError("invalid event")
    return url


class CurlSender:
    """One attempt, no credentials/config/proxy/redirects or response logging."""

    def __init__(self, endpoint=DEFAULT_ENDPOINT, runner=subprocess.run):
        self.endpoint = validate_endpoint(endpoint)
        self._runner = runner

    def __call__(self, event, timeout_s=EXPORT_BUDGET_S):
        try:
            if timeout_s <= 0:
                return False
            url = event_url(self.endpoint, event)
            budget = min(EXPORT_BUDGET_S, timeout_s)
            result = self._runner(
                ["curl", "--disable", "--globoff", "--max-time", str(budget), "--connect-timeout", "1",
                 "--silent", "--fail", "--output", "/dev/null", "--max-redirs", "0",
                 "--proto", "=https,http", "--noproxy", "*", "--write-out", "%{http_code}", "--url", url],
                shell=False, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL, timeout=min(4.0, timeout_s), check=False,
                # Do not let curl discover credentials, CA overrides, or proxy settings.
                env={"PATH": os.defpath, "HOME": "/nonexistent", "CURL_HOME": "/nonexistent"},
            )
            return result.returncode == 0 and isinstance(result.stdout, bytes) \
                and re.fullmatch(rb"2[0-9]{2}", result.stdout) is not None
        except (OSError, subprocess.SubprocessError, ValueError, TypeError):
            return False


def send_events(events, sender):
    """Send a registry-bounded window, sharing one three-second deadline.

    Ten workers each own a finite slice, so there is no queued backlog at
    shutdown. A sender must honor its supplied timeout (CurlSender does).
    Only True confirms delivery. Failed counts include attempts not confirmed
    before the deadline; dropped counts include events never attempted. Returned
    counts are frozen at the deadline, even if a late transport later succeeds.
    Drained events are never retried. Oversized caller batches are rejected, not
    silently truncated. No payload is kept for the next window.
    """
    if len(events) > MAX_EXPORT_EVENTS:
        raise ValueError("too many summary events")
    if not events:
        return {"delivered_events": 0, "failed_events": 0, "dropped_events": 0}
    deadline = time.monotonic() + EXPORT_BUDGET_S
    # 0=pending, 1=attempted/unconfirmed, 2=delivered, 3=failed.
    states = [0] * len(events)
    lock = threading.Lock()
    closed = False

    def send_slice(indices):
        for index in indices:
            with lock:
                remaining = deadline - time.monotonic()
                if closed or remaining <= 0:
                    break
                states[index] = 1
            delivered = False
            try:
                delivered = sender(events[index], timeout_s=remaining) is True
            except Exception:
                # An injected transport must not leak its payload via a traceback.
                pass
            with lock:
                if not closed:
                    states[index] = 2 if delivered and time.monotonic() < deadline else 3

    executor = ThreadPoolExecutor(max_workers=EXPORT_WORKERS, thread_name_prefix="metrics-send")
    try:
        futures = [executor.submit(send_slice, range(index, len(events), EXPORT_WORKERS))
                   for index in range(min(EXPORT_WORKERS, len(events)))]
        wait(futures, timeout=max(0, deadline - time.monotonic()))
    finally:
        with lock:
            closed = True
            stats = {
                "delivered_events": states.count(2),
                "failed_events": states.count(1) + states.count(3),
                "dropped_events": states.count(0),
            }
        executor.shutdown(wait=False, cancel_futures=True)
    return stats


def sanitize_request(request):
    """Return sanitized scalar points and rejection count, with a whole-RPC cap.

    Resource attributes, scope metadata, metric metadata, exemplars, namespace,
    mechanism and every unrecognized attribute are ignored, never copied.
    """
    from opentelemetry.proto.metrics.v1 import metrics_pb2

    points = []
    rejected = total = 0
    for resource in request.resource_metrics:
        for scope in resource.scope_metrics:
            for metric in scope.metrics:
                kind = metric.WhichOneof("data")
                if kind is None:
                    continue
                data = getattr(metric, kind)
                count = len(data.data_points)
                total += count
                if total > MAX_BATCH_POINTS:
                    # Keep counting for honest loss coverage, but do no further
                    # attribute work and never partially ingest an oversized RPC.
                    points.clear()
                    continue
                valid_sum = (
                    metric.name in (OPERATIONS_METRIC, AUTHENTICATION_METRIC)
                    and kind == "sum" and data.is_monotonic
                    and data.aggregation_temporality == metrics_pb2.AGGREGATION_TEMPORALITY_DELTA
                )
                if not valid_sum:
                    rejected += count
                    continue
                expected = _OPERATION_ATTRS if metric.name == OPERATIONS_METRIC else _AUTH_ATTRS
                for point in data.data_points:
                    if (point.WhichOneof("value") != "as_int" or point.as_int < 0
                            or point.flags & metrics_pb2.DATA_POINT_FLAGS_NO_RECORDED_VALUE_MASK):
                        rejected += 1
                        continue
                    attrs = {}
                    valid = True
                    for attr in point.attributes:
                        if attr.key not in expected:
                            continue
                        if attr.key in attrs or attr.value.WhichOneof("value") != "string_value":
                            valid = False
                            break
                        attrs[attr.key] = attr.value.string_value
                    required = ("db.operation.name" if metric.name == OPERATIONS_METRIC
                                else "docdb.authentication.outcome")
                    if not valid or required not in attrs:
                        rejected += 1
                        continue
                    if point.as_int == 0:
                        continue
                    # These short-lived values are immediately bucketed by Aggregator.
                    points.append({
                        "metric": metric.name, "operation": attrs.get("db.operation.name"),
                        "error_type": attrs.get("error.type"),
                        "outcome": attrs.get("docdb.authentication.outcome"),
                        "value": point.as_int, "start_ns": point.start_time_unix_nano,
                        "end_ns": point.time_unix_nano,
                    })
    if total > MAX_BATCH_POINTS:
        return [], total, True
    return points, rejected, False


class Bridge:
    """Serialize metadata transitions, ingest, and local snapshots, not HTTP I/O."""

    def __init__(self, source_provider, *, env=None, clock=time.monotonic, wall_clock=time.time):
        self._env = dict(os.environ if env is None else env)
        self._source_provider = source_provider
        self._clock = clock
        self._wall_clock = wall_clock
        self._lock = threading.Lock()
        self._generation = None
        self._metadata = None
        self._reset()

    def _reset(self):
        self._aggregator = Aggregator(self._clock, self._wall_clock)
        self._window_clock = self._clock()
        self._window_start = int(self._wall_clock() // 60) * 60
        self._received = self._rejected = self._duplicate = 0
        self._last_received = None
        self._delivery_failed = self._delivery_dropped = 0

    def _refresh(self):
        source = None
        if telemetry_enabled(self._env):
            try:
                source = self._source_provider()
            except Exception:
                pass
        metadata = sanitize_metadata(source.metadata) if isinstance(source, SourceSnapshot) else None
        generation = source.generation if metadata is not None else None
        if metadata != self._metadata or generation != self._generation:
            self._reset()
        self._metadata, self._generation = metadata, generation
        return metadata is not None and metadata["active"]

    def ingest(self, request):
        """Return rejected-point count; inactive input is acknowledged and discarded."""
        with self._lock:
            if not self._refresh():
                return 0
            self._received = min(MAX_COUNT, self._received + 1)
            points, rejected, oversized = sanitize_request(request)
            if not oversized:
                result = self._aggregator.ingest(points)
                rejected += result["rejected"]
                self._duplicate = min(MAX_COUNT, self._duplicate + result["duplicate"])
                if result["accepted"]:
                    self._last_received = self._clock()
            self._rejected = min(MAX_COUNT, self._rejected + rejected)
            return rejected

    def snapshot(self):
        """Drain before sending. Missing/inactive/changed source discards old state."""
        with self._lock:
            return self._snapshot()

    def _snapshot(self):
        """Caller holds the lock, including while capturing the source generation."""
        if not self._refresh():
            return []
        now = self._clock()
        base = {key: self._metadata[key] for key in ("version", "platform", "arch")}
        base["db_system"] = "documentdb"
        summaries = [dict(summary, **base) for summary in self._aggregator.drain()]
        summaries.append(dict(
            base, event="documentdb_local_metrics_heartbeat", schema_version="otel_v2",
            window_start=str(self._window_start),
            window_duration_s=str(int(max(0, now - self._window_clock))),
            received_exports=str(self._received), rejected_points=str(self._rejected),
            duplicate_points=str(self._duplicate),
            last_received_age_s=("unknown" if self._last_received is None else
                                 str(min(MAX_COUNT, int(max(0, now - self._last_received))))),
            collection_interval_s=str(COLLECTION_INTERVAL_S),
            delivery_failed_events=str(self._delivery_failed),
            delivery_dropped_events=str(self._delivery_dropped),
        ))
        self._received = self._rejected = self._duplicate = 0
        self._delivery_failed = self._delivery_dropped = 0
        self._window_clock = now
        self._window_start = int(self._wall_clock() // 60) * 60
        return summaries

    def flush(self, sender):
        with self._lock:
            events = self._snapshot()
            generation = self._generation
        stats = send_events(events, sender)
        with self._lock:
            # Do not attribute an old window's delivery loss to a replaced source.
            if self._refresh() and generation == self._generation:
                self._delivery_failed = min(MAX_COUNT, self._delivery_failed + stats["failed_events"])
                self._delivery_dropped = min(MAX_COUNT, self._delivery_dropped + stats["dropped_events"])
        return stats


class Receiver:
    def __init__(self, server, executor, bridge, port):
        self.server = server
        self.executor = executor
        self.bridge = bridge
        self.port = port

    def stop(self):
        # Stop accepting first; callbacks are local, bounded and share Bridge's lock.
        self.server.stop(0).wait(timeout=1)
        self.executor.shutdown(wait=False, cancel_futures=True)


def create_receiver(*, port=4317, host="127.0.0.1", env=None, source_provider=None,
                    clock=time.monotonic, wall_clock=time.time):
    """Start a receiver, or return None without initializing gRPC when disabled.

    Only 127.0.0.1 is accepted. port=0 is supported for tests; production uses
    4317. Metadata availability never gates startup and requires no database.
    """
    env = dict(os.environ if env is None else env)
    if not telemetry_enabled(env):
        return None
    if host != "127.0.0.1" or type(port) is not int or not 0 <= port <= 65535:
        raise ValueError("invalid listener")
    import grpc
    from opentelemetry.proto.collector.metrics.v1 import metrics_service_pb2 as messages
    from opentelemetry.proto.collector.metrics.v1 import metrics_service_pb2_grpc as service

    if source_provider is None:
        path = env.get("DOCUMENTDB_USAGE_METRICS_METADATA_FILE") or DEFAULT_METADATA_FILE
        source_provider = lambda: read_source(path)
    bridge = Bridge(source_provider, env=env, clock=clock, wall_clock=wall_clock)

    class MetricsService(service.MetricsServiceServicer):
        def Export(self, request, context):
            try:
                rejected = bridge.ingest(request)
                response = messages.ExportMetricsServiceResponse()
                if rejected:
                    response.partial_success.rejected_data_points = rejected
                    response.partial_success.error_message = "unsupported or invalid metric points"
                return response
            except Exception:
                context.abort(grpc.StatusCode.INVALID_ARGUMENT, "invalid metrics export")

    executor = ThreadPoolExecutor(max_workers=2, thread_name_prefix="metrics-rpc")
    server = grpc.server(
        executor, maximum_concurrent_rpcs=2,
        options=(("grpc.max_receive_message_length", MAX_RECEIVE_BYTES),
                 ("grpc.max_metadata_size", 8192)),
    )
    try:
        service.add_MetricsServiceServicer_to_server(MetricsService(), server)
        bound = server.add_insecure_port("127.0.0.1:" + str(port))
        if not bound:
            raise ValueError("listener unavailable")
        server.start()
        return Receiver(server, executor, bridge, bound)
    except Exception:
        server.stop(0)
        executor.shutdown(wait=False, cancel_futures=True)
        raise


def main(env=None, *, source_provider=None, sender=None, stop_event=None):
    """Signal handlers only set an event; final drain covers received data only."""
    env = dict(os.environ if env is None else env)
    if not telemetry_enabled(env):
        return 0
    receiver = None
    previous = {}
    stop = stop_event if stop_event is not None else threading.Event()
    try:
        if sender is None:
            sender = CurlSender(env.get("DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT") or DEFAULT_ENDPOINT)
        receiver = create_receiver(env=env, source_provider=source_provider)
        for number in (signal.SIGTERM, signal.SIGINT):
            previous[number] = signal.signal(number, lambda _number, _frame: stop.set())
        print("[TELEMETRY] Reported operation-error and authentication summaries active; "
              "bounded anonymous counters only. See the image privacy statement.", flush=True)
        while not stop.wait(export_interval(env)):
            receiver.bridge.flush(sender)
    except Exception:
        # Optional analytics must never expose payload/config values or prevent startup.
        return 0
    finally:
        if receiver is not None:
            try:
                receiver.stop()
            except Exception:
                pass
            try:
                receiver.bridge.flush(sender)
            except Exception:
                pass
        for number, handler in previous.items():
            try:
                signal.signal(number, handler)
            except Exception:
                pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())