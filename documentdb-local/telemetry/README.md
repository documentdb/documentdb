# Local metrics summaries

The opt-out collector bundled in the local DocumentDB image summarizes
**existing gateway metrics**. It uses OTLP metrics without modifying gateway code.
No new request observer, trace exporter, or log scraper is
installed. Default-on launch/liveness usage events are unchanged.
Read the [privacy statement](../PRIVACY.md) before starting the image.

## Requirements and setup

- Use one local database container. This is not a multi-gateway
  collector and must not receive metrics from additional instances.
- The database image must bundle a gateway that exposes
  `docdb.gateway.operations` and `docdb.gateway.authentication.attempts` as
  monotonic OTLP DELTA sums. An older image without those instruments is not
  eligible. Use an image that includes the bundled collector and updated startup
  scripts; pulling an older image does not install this feature.
- Collection is enabled by default when the bundled collector is installed and existing
  usage collection is enabled. Set `DOCUMENTDB_ERROR_TELEMETRY=false` to disable
  summaries. This advanced environment setting is not a
  new CLI flag or an entry in the image's settings registry.
- Do not configure another metrics exporter for the same gateway. The setup
  helper refuses to replace existing operator `TelemetryOptions.Metrics`
  settings or OTEL metrics endpoint configuration, even an explicitly disabled
  caller-provided configuration. A disabled metrics block copied unchanged from
  the fixed bundled image template is recognized as an image default, not an
  operator exporter. Explicit gateway configuration ownership and enabled
  operational telemetry also prevent automatic configuration.

Plain `docker run` needs no telemetry-specific setup. Use the normal image
credentials and port settings. To disable only summaries, add
`-e DOCUMENTDB_ERROR_TELEMETRY=false` before the image name.

For Compose, first follow the credential setup in the
[base Compose walkthrough](../examples/docker-compose/README.md). From its
directory, with both credential variables still set, start the default stack:

```bash
docker compose pull
docker compose up -d
docker compose ps
```

PowerShell uses the same Compose commands. To disable only summaries before
starting or recreating the stack:

```powershell
$env:DOCUMENTDB_ERROR_TELEMETRY = 'false'
```

The base Compose configuration reuses environment controls in the insights file.
Using both files remains supported, but no companion, bind-mounted helper,
shared volume, or local build is required. The image contains the collector
and its pinned Python dependencies in a dedicated virtual environment.

The collector runs in the database container. Its OTLP gRPC
receiver binds only to `127.0.0.1:4317`; **do not publish port 4317**. The helper
intentionally enables **only metrics** to that loopback destination, with a
60-second export interval and a one-second gateway export timeout. Operational
OTLP is otherwise disabled by default. Existing trace settings are not changed,
and the collector does not accept or forward traces.

The database startup helper atomically replaces
`/run/documentdb-usage/source.json` with exactly `active`, `version`, `platform`,
and `arch` in the container's runtime filesystem, not the database data volume.
These describe the actual database image, not OTLP resource names.
`platform` is the container OS, not the host OS.
Missing or inactive source metadata must not be interpreted as consent.
The privacy statement ships at `/home/documentdb/PRIVACY.md` and remains
available without network access.

### Opt-outs and configuration conflicts

The bridge inherits `NO_ANALYTICS`, `DO_NOT_TRACK`, and the
`CI`, `GITHUB_ACTIONS`, and `TF_BUILD` exclusions. The current shared consent
helper excludes nonempty CI markers, including `false`, but not empty values
such as `CI=`. Explicitly disable usage collection in pipelines rather than
relying on empty markers.
The bridge also requires the resolved
usage-collection setting: `--disable-usage-telemetry` wins even if the original
environment requested collection. The default Compose setup forwards the
listed controls and CI markers. For other launch methods, host variables must
reach the containers; setting a CI marker only on the host is insufficient.

The helper leaves operator metrics configuration unchanged and marks the bridge
inactive on a conflict. Do not remove a working exporter merely to enable this
feature. An empty summary or an inactive bridge is not a zero-error deployment.
To disable the bridge, set `DOCUMENTDB_ERROR_TELEMETRY=false` and recreate the
database container. Unsetting this variable restores the enabled default; an empty or
malformed value disables collection. Disabling usage collection also disables
bridge export. Ordinary database startup must not depend on the
analytics endpoint being reachable.

## Local input and privacy boundary

The receiver accepts only the two allowlisted metrics as monotonic DELTA sums.
CUMULATIVE sums are rejected, not converted. Existing OTLP exports can contain
database/collection namespace attributes and resource labels. The receiver
**temporarily sees these labels while decoding**, then immediately discards
them before retaining aggregate counters. It must not be described as software
that never reads names.

For `docdb.gateway.operations`, the receiver uses the operation and `error.type`.
The latter contains gateway `ErrorCode` display names or numeric spellings,
not arbitrary message text. Missing/empty `error.type` is treated as success;
other values are mapped by fixed lookup to one of 149 allowlisted `ErrorCode`
names or `UnknownError`. A name and its decimal numeric spelling are equivalent:
`Unauthorized` and `13` both become `Unauthorized`. Unknown values, including
opaque location codes, become `UnknownError`; no raw input spelling survives.
The lookup is compiled into the bridge, not loaded from source files at runtime.
Only nine operation families survive: `find`, `aggregate`, `insert`, `update`,
`delete`, `get_more`, `auth`,
`admin`, and `other`.

The eight error categories are `authentication`, `authorization`,
`invalid_request`, `duplicate_key`, `timeout`, `unsupported`, `internal`, and
`other`. Category assignment is another fixed lookup of canonical names, not
numeric ranges or message heuristics. Allowlisted names without a specific
category, and `UnknownError`, map to `other`. Exact-name error counts are retained
alongside these categories; names such as `HostUnreachable` and `OutOfDiskSpace`
remain distinct even though both have category `other`. No raw messages, root
causes, or `ErrorKind` details are retained or exported. No message parsing or
error enrichment is performed. Errors embedded in a successful command result
are not visible unless the existing operation metric sets `error.type` for that
completion.

`docdb.gateway.authentication.attempts` provides a separate terminal
`success`/`failure` outcome. Its failures can include backend or connection-pool
exceptions. This is **not a credential-rejection rate**. Authentication metric
failures are not added to operation `failed_count`; doing so would conflate two
instruments and can double count activity.

The bridge never exports messages, queries, documents, credentials, database or
collection names, user names, hostnames, installation IDs, source IP fields, or
enrichment. No transport source-IP or identity fields from Scarf's exported raw
data are retained for the project dashboard. Scarf itself necessarily sees the
source IP of an HTTPS request; see the [network disclosure](../PRIVACY.md#31-information-inherent-to-any-network-request).

## Export contract

Each remote event is an HTTPS GET with URL-encoded query parameters and no body.
Plaintext HTTP is accepted only to literal loopback addresses for local test
collectors; remote HTTP is rejected. Every
event has the five base fields `version`, `platform`, `arch`, `db_system`
(`documentdb`), and `event`. Bridge events additionally use
`schema_version=otel_v2`, `window_start` (UTC Unix seconds, rounded down to a
minute), and `window_duration_s` (elapsed monotonic seconds).

| Event | Additional fields |
|---|---|
| `documentdb_local_operation_summary` | `operation`, `completed_count`, `failed_count`, and the eight `error_<bucket>_count` fields |
| `documentdb_local_authentication_summary` | `success_count`, `failed_count` |
| `documentdb_local_error_summary` | `error_type` (canonical allowlisted name or `UnknownError`), `error_count` (positive reported failed-operation count) |
| `documentdb_local_metrics_heartbeat` | `received_exports`, `rejected_points`, `duplicate_points`, `last_received_age_s`, `collection_interval_s`, `delivery_failed_events`, `delivery_dropped_events` |

All bridge fields are serialized as strings. `otel_v2` applies to all four
bridge event types, not to the unchanged default launch/liveness events.

The heartbeat fields describe collector health, not database activity.
`received_exports` counts active receiver RPCs, including those with no accepted
points; `rejected_points` and `duplicate_points` count points, not operations.
`last_received_age_s` is the monotonic age since a positive point was accepted,
or `unknown` before any such acceptance in the current source generation.
`collection_interval_s=60` describes the configured gateway collection cadence,
not the hourly summary cadence. Show the latest Scarf receive time as well as
this age; an old heartbeat cannot establish current collector freshness.
The dashboard must distinguish inactive/not receiving, healthy
but empty, and populated windows; neither a heartbeat nor the absence of an
operation summary establishes a zero-error population.

For each populated operation window, `completed_count` includes successes and
failures, `failed_count` is the sum of all eight error counters, and each failed
completion contributes to exactly one category and one canonical error name.
Across the same complete local window, the sum of exact-name `error_count`
values equals the sum of operation `failed_count` values. Do not add these two
representations together. Exact-name rows have no operation dimension, and
separate authentication attempts contribute to neither representation.
Empty operation/authentication windows and zero-count error names do not emit
synthetic population rows. Counters are bounded in process
memory and are not a durable event log.

The receive limit is 4 MiB per gRPC message and 8192 points per batch. A replay
cache retains at most 1024 normalized batch fingerprints for 300 seconds. This
is bounded best-effort duplicate suppression, not exactly-once delivery:
repartitioning an export can bypass it, and identical sanitized batches from
different sources can collide. Only one gateway source is supported.

DELTA points are rejected if their interval starts more than 300 seconds before
collector time or ends more than 60 seconds ahead of it. This age check applies
to the start, not just the end: delayed or long-interval exports can be lost.
Gateway exports configured by this overlay use a 60-second interval.

Summary scheduling uses monotonic time, hourly by default, with a minimum of
60 seconds. A drained window contains at most 161 events: nine operation
families, one authentication summary, 150 error-name summaries (149 names plus
`UnknownError`), and one heartbeat. Ten workers share a **single three-second
deadline for the entire window**, not three seconds per event. Each populated
error name produces one summary request for its accumulated count, not an HTTP
request for every error occurrence. There is no retry, disk spool, or payload
backlog for the next window.

The next window's heartbeat reports the previous flush's bounded losses as
`delivery_failed_events` (attempted but not confirmed before the deadline) and
`delivery_dropped_events` (never attempted). These count summary **events**, not
lost operations. A failed event is not evidence of a definite server rejection:
a transport may have delivered it without timely confirmation. Late results
do not revise the frozen counts. Loss counters reset on snapshot and source
generation changes; the loss report itself can be lost and is not a durable
accounting record. A best-effort collector stop
does not add any gateway drain guarantee. Crashes, startup/shutdown races,
exports sent before the receiver is ready, and lost final windows remain known
coverage gaps.
The entrypoint gives the collector at most ten seconds to stop, covering an
outstanding three-second periodic send, receiver shutdown, and a three-second
final drain. A collector startup failure or later exit does not stop the database
or change its health status. Collection resumes on the next container start;
the collector is not restarted within a running container.

## Interpreting summaries and dashboard status

Compute a pooled operation failure rate as
`sum(failed_count) / sum(completed_count)`, weighting by completed operations,
not by averaging per-window or per-instance percentages. A zero denominator
means **undefined**, not zero. Keep authentication outcomes separate and label
them as terminal authentication outcomes, not rejected credentials. Missing
windows and rejected/duplicate points constrain what can be inferred.

The reliable payload dimensions are the image release, container
platform/architecture, operation family, fixed error categories, and canonical
error names. Feature adoption and client SDK usage are unavailable from these
metrics. Do not infer either from operation
counts or from discarded resource attributes.

### Dashboard interpretation

Scarf's native string-value frequency view counts summary events with each
attribute value, not the numeric sum of `error_count`. To calculate reported
error totals, group by `error_type` and sum the numeric `error_count` values.
Verify that the selected analytics view supports numeric aggregation before
interpreting chart bars as operation or error totals.

Use the same account/package, event types, `otel_v2` schema, release, platform,
architecture, and complete UTC receive-time range for compared bridge charts.
Deduplicate any exported validation rows by Scarf event ID before summing;
`window_start` is approximate metadata, not a unique event key. Reconcile
exact-name error totals with operation failures over matching complete windows,
accounting for delivery loss. Compare equal complete UTC periods with identical
filters, not partial days or differently filtered populations. Keep default
launch and liveness series separate and do not apply an `otel_v2` filter to them.
Events, operations, downloads, and source estimates are not counts of unique
people, customers, or installations; freshness is not a population count.

## Tests

Run from the local-image source directory in the repository's devcontainer or
in the built companion image with the source/tests available. Receiver tests
require its installed gRPC and OTLP protobuf dependencies; a pure aggregation
test pass alone does not validate the receiver or a live Compose deployment.

```bash
python3 -m unittest discover -s telemetry/tests
python3 -m unittest discover -s scripts/documentdb_local_tests -p test_otel_usage_configuration.py
python3 -m unittest discover -s scripts/documentdb_local_tests -p test_usage_telemetry.py
```

The configuration tests also require Bash and `jq`. They verify default-on and opt-out
precedence, source metadata, refusal to overwrite operator metrics settings,
and fail-closed configuration. They do not prove a particular published image
exposes the required instruments or that Scarf dashboard access is available.

The existing local-image CI discovery also includes
[test_otel_usage_bridge.py](../scripts/documentdb_local_tests/test_otel_usage_bridge.py).
It runs the standard-library aggregation suite and builds the companion's test
target using the runner's Docker engine. A missing engine fails CI rather than
silently omitting receiver tests. Local source-only runs may skip the image
test when Docker is unavailable. `DOCUMENTDB_USAGE_TEST_PACKAGE_INDEX` can
select a trusted public package mirror for this test build.

The companion Dockerfile also has a `test` target, which runs the aggregation,
real loopback gRPC/HTTP, and startup-helper tests while building. Set the optional
`PYTHON_PACKAGE_INDEX` build argument to a trusted package mirror if the default
PyPI download host is unavailable. TLS verification remains enabled.

### Single-container smoke validation

Build the local database image containing this collector, then run
[tests/run-smoke.ps1](tests/run-smoke.ps1) from PowerShell with
`-Image <local-image-tag>`. The default tag is
`documentdb-local:bundled-telemetry-review`.
The runner starts one disposable database container with `docker run`, fresh
credentials and data, no published ports, and networking disabled. It starts
an HTTP capture inside that container, runs successful reads/writes, a typed
command error, and a rejected login, then observes two actual OTLP collection
intervals with a test-only sixty-second summary interval. Production remains
hourly by default. All HTTP stays on loopback, never sent to Scarf.
The runner checks count/bucket invariants, separate authentication outcomes,
image version attribution, and namespace-canary exclusion. It kills the
collector and verifies database health, then checks summary-only and shared
opt-outs, CI suppression, malformed settings, operational-exporter conflicts,
and the CLI opt-out in fresh containers. It removes its containers and volumes.
It requires Docker and the built local database image, not Compose or a
Python/database toolchain on the host.