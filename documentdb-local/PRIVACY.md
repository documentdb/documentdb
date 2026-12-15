# Privacy Statement for `documentdb-local`

**Effective date:** 14 December 2026
**Applies to:** the `documentdb-local` container image, including its bundled
metrics-summary collector, and no other distribution of this project.

### What `documentdb-local` is

`documentdb-local` is the single-container distribution of DocumentDB,
published as `ghcr.io/documentdb/documentdb/documentdb-local` and often
retagged locally as `documentdb`. One container holds everything needed to run
DocumentDB on one machine: a PostgreSQL server with the DocumentDB extensions
installed, and the DocumentDB gateway that accepts client connections on port
`10260`. It is intended for local development, evaluation, and testing, and it
is started with a command of this form:

```bash
docker run -dt -p 10260:10260 --name documentdb-container documentdb \
    --username <username> --password <password>
```

It is sometimes called the emulator, and the two default telemetry event names below
(`emulator_launch` and `emulator_heartbeat`) use that older term.

Everything in this statement concerns that image and its bundled collector.
It does not describe other ways of running DocumentDB; see
[Section 1](#1-scope).

### What this statement covers

The `documentdb-local` container image collects a small amount of anonymous
usage data to help the DocumentDB project understand how the software is used
and prioritize maintenance and compatibility work. This statement describes
what is collected, why, who receives it, how long it is kept, and how to turn
it off.

Usage data collection is **enabled by default** and may be disabled at any time
by the operator. See [Section 6, Your choices](#6-your-choices).

The image starts its bundled metrics-summary collector with collection
**enabled by default**, including plain `docker run`, subject to the same usage opt-outs. Set
`DOCUMENTDB_ERROR_TELEMETRY=false` to disable summaries alone. It summarizes existing
gateway metrics, not logs or traces. Its additional fields and temporary access
to OTLP labels are disclosed separately below. No companion container, Compose
setup, or runtime dependency download is required.

In this statement, **"operator"** means the person or organization that deploys
or administers the `documentdb-local` container. The operator is the party able
to set the controls described here; someone who merely connects to the database
generally cannot. The procedural sections address the operator as "you".
"User" is reserved for data a user stores and for names a user chooses, and is
never used for the party configuring the container.

This statement ships inside the container image at
`/home/documentdb/PRIVACY.md` so that it can be read without network access:

```bash
docker run --rm --entrypoint cat documentdb-local /home/documentdb/PRIVACY.md
```

---

## Summary

| | |
|---|---|
| What is collected | Launch/liveness events: image version, container operating system, CPU architecture, database-system constant, and event name. Summary bridge: bounded operation/error and terminal authentication counts, window metadata, and collector-health counters. See [Section 2](#2-data-we-collect). |
| What is never exported | Database contents, queries, credentials, user-chosen names, or installation identifiers. The optional OTLP receiver temporarily sees namespace/resource labels and immediately discards them. See [Section 3](#3-data-we-do-not-collect). |
| When it is sent | Launch/liveness events: at startup and periodically. Summary bridge: summary windows, hourly by default. |
| Why | To estimate adoption and compatibility needs; optional summaries also describe observed operation failures and collector health. |
| Who receives it | [Scarf](https://scarf.sh), a third-party analytics provider. Its handling of what it receives is governed by its own privacy policy. See [Section 4](#4-third-party-involvement). |
| Who can access it within the project | Authorized project participants who need it for project governance, maintenance, compatibility planning, or adoption analysis. See [Section 4.4](#44-access-within-the-project). |
| Retention | Determined by Scarf, not by this image. See [Section 5](#5-retention). |
| How to disable it | `--disable-usage-telemetry`, `DOCUMENTDB_USAGE_TELEMETRY=false`, `NO_ANALYTICS=1`, or `DO_NOT_TRACK=1` disables both usage paths. `DOCUMENTDB_ERROR_TELEMETRY=false` disables summaries alone. See [Section 6](#6-your-choices). |
| In automated environments | Not automatic. See [Section 6.4](#64-automated-environments). |
| Scope | The local container image, including its bundled collector, for plain container and Compose startup. See [Section 1](#1-scope). |

---

## 1. Scope

This statement applies **only** to the `documentdb-local` container image
described under [What `documentdb-local` is](#what-documentdb-local-is) and the
bundled collector described in [Section 2.3](#23-metrics-summary-bridge).

It does **not** describe project usage collection in any of the following:

- The DocumentDB PostgreSQL extensions, whether built from source or installed
  from a package. This includes the same extensions the image itself bundles:
  it is the image's entrypoint that collects, not the database.
- The DocumentDB gateway on its own. Its existing operational metrics can be
  consumed by the bundled collector when used with this local image; the
  gateway does not itself send these usage summaries to Scarf.
- Any deployment of DocumentDB assembled from the above without this image.
- Any third-party or managed service that packages DocumentDB. Such services
  are governed by their own privacy statements and are outside the control of
  this project.

Default launch/liveness collection exists in the image's entrypoint shell
script ([scripts/usage_telemetry.sh](scripts/usage_telemetry.sh)). It is not
invoked on the path that serves a database request. The bundled collector
instead aggregates existing gateway OTLP metrics outside that request path;
it adds no gateway observer and does not modify gateway code.

### 1.1 Two distinct features named "telemetry"

This project contains two unrelated features that are both commonly called
"telemetry". They serve different audiences and send data to different
destinations. This statement covers project usage collection, including the
optional bridge that deliberately consumes a restricted subset of operational
metrics.

| | Operational metrics | Usage data (this statement) |
|---|---|---|
| Intended audience | The operator running the instance | The DocumentDB project |
| Destination | An endpoint the operator configures | A collection endpoint, configurable |
| Mechanism | OpenTelemetry OTLP | HTTP GET request, HTTPS by default |
| Frequency | Request observations, exported in batches | At startup, then periodically; optional summary windows |
| Control | `--enable-telemetry` / `ENABLE_TELEMETRY` | `--usage-telemetry` / `DOCUMENTDB_USAGE_TELEMETRY` |
| Default | Disabled | Enabled |

For the default image, setting `ENABLE_TELEMETRY=false` does **not** disable
usage data collection, and `--disable-usage-telemetry` does not disable an
operator's independently configured operational exporter. The optional bridge
is an explicit exception to independence: its helper enables only metrics to
loopback, requires usage consent, and refuses conflicting operator metrics
configuration. It does not enable traces.

---

## 2. Data we collect

The launch/liveness emitter transmits two event types. The summary bridge adds the four
event types in Section 2.3. Each is an HTTP GET request carrying its attributes
as URL query parameters. No request body is sent.

The default endpoint uses HTTPS, so transmissions are encrypted in transit
unless an operator changes the destination. An operator who overrides
`DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT` with an `http://` address is transmitting
the fields below without encryption; that is permitted so that a collector on a
trusted local network can be used, but it is the operator's choice and the
default emitter does not refuse it. The optional bridge requires HTTPS for
remote destinations; plaintext HTTP is permitted only to a literal loopback
address for a local test collector.

### 2.1 Startup event

Transmitted once per container start, after the database is confirmed to be
serving.

| Field | Example | Description |
|-------|---------|-------------|
| `event` | `emulator_launch` | Fixed event name |
| `version` | `0.109-0` | Image release version, read from `/version.txt` |
| `platform` | `linux` | Container operating system name, lowercased, not host OS |
| `arch` | `x86_64` | CPU architecture |
| `db_system` | `documentdb` | Fixed constant |

### 2.2 Liveness event

Transmitted repeatedly at the configured interval (one hour by default) for as
long as the container continues to run. It carries the same five fields, with
`event` set to `emulator_heartbeat`.

The two events serve distinct purposes. Startup events indicate how often the
software is launched. Liveness events indicate which deployments remain in use,
and for how long, which is what distinguishes a sustained deployment from a
single trial run.

**The five fields listed above are the complete set for the two default events.**
The optional bridge's additional fields are listed next.

### 2.3 Metrics-summary bridge

The bundled collector starts by default when usage collection is
enabled, unless `DOCUMENTDB_ERROR_TELEMETRY=false` or another usage opt-out is
set. It runs inside the local database container and
receives existing monotonic DELTA OTLP gRPC metrics on `127.0.0.1:4317`, with
no published receiver port. It does not scrape logs, receive traces, or add a
request observer. Only one gateway source is supported; cumulative metrics
are rejected rather than converted.

The startup helper publishes only `active`, `version`, `platform`, and `arch`
in `/run/documentdb-usage/source.json`, atomically replaced on each boot in
the container's runtime filesystem, not the persistent database volume.
Source fields describe the actual database image, not resource names.
Existing operator `TelemetryOptions.Metrics` or
OTEL metrics endpoint configuration is not overwritten; a conflict leaves
the bridge inactive. The startup helper enables only the existing metrics
exporter to loopback, not general operational telemetry or traces.

Every bridge event carries the same five base fields as the default events,
plus `schema_version=otel_v2`, `window_start` (UTC Unix seconds rounded down
to a minute), and `window_duration_s` (elapsed monotonic seconds):

| Event | Additional fields and meaning |
|---|---|
| `documentdb_local_operation_summary` | `operation`, `completed_count`, `failed_count`, and eight `error_<bucket>_count` counters |
| `documentdb_local_authentication_summary` | `success_count`, `failed_count` for terminal authentication outcomes |
| `documentdb_local_error_summary` | `error_type` (canonical allowlisted name or `UnknownError`) and positive `error_count` |
| `documentdb_local_metrics_heartbeat` | `received_exports`, `rejected_points`, `duplicate_points`, `last_received_age_s`, `collection_interval_s`, `delivery_failed_events`, `delivery_dropped_events` |

All bridge values are strings on the wire. The two default events do not acquire
the bridge schema or these additional fields.

Operation families are fixed to `find`, `aggregate`, `insert`, `update`,
`delete`, `get_more`, `auth`, `admin`, and `other`. Error buckets are fixed to
`authentication`, `authorization`, `invalid_request`, `duplicate_key`,
`timeout`, `unsupported`, `internal`, and `other`. The operation metric
`docdb.gateway.operations` uses `error.type` display names or numeric codes,
mapped by a compiled fixed lookup to 149 allowlisted `ErrorCode` names plus
`UnknownError`. Names and their decimal code spellings are equivalent; for
example, `Unauthorized` and `13` retain only canonical `Unauthorized`.
Unknown spellings and opaque location codes retain only `UnknownError`.
Canonical names also map by fixed lookup to the eight categories; names without
a specific category, and `UnknownError`, map to `other`. No raw input spelling,
message, root cause, or `ErrorKind` detail is retained or exported. No runtime
source-file lookup, message parsing, or exception enrichment is performed.
The bridge does not discover errors embedded in results that the metric marks
successful. Each reported failed operation contributes to one category and
one canonical name, so exact-name `error_count` totals equal operation
`failed_count` totals across the same complete local window. These are two
representations of the same failures, not counts to add together.

The separate `docdb.gateway.authentication.attempts` instrument reports terminal
success/failure, including failures caused by backend or connection-pool
exceptions. These are **not credential-rejection counts** and are not added
to command errors. Summaries do not measure feature adoption or client SDK use.

The receiver decodes existing namespace/resource labels but immediately
discards them before retaining counters. Receive limits are 4 MiB per message
and 8192 points per batch. Process counters and a replay cache are bounded;
the cache holds at most 1024 normalized batches for 300 seconds, not durable
identifiers. DELTA interval starts older than 300 seconds and ends more than
60 seconds ahead of collector time are rejected. Delayed or long-interval
exports and clock skew therefore create coverage gaps. Summaries use an
hourly monotonic interval by default, minimum 60 seconds. Each drained window
has at most 161 events: nine operation summaries, one authentication summary,
150 canonical error summaries (149 names plus `UnknownError`), and one
heartbeat. Ten workers share a single three-second deadline for the whole
window, not a separate three-second budget per event. An error summary sends
an accumulated count per populated name, not one HTTP request per occurrence.
There is no retry, disk spool, or retained payload backlog. Collector shutdown
is best effort, with no new gateway drain guarantee. Crashes and races can lose
final windows.

`received_exports` counts active receiver RPCs, even without accepted points;
rejection and duplicate counters count metric points, not operations.
`last_received_age_s` is the monotonic age since an accepted positive point,
or `unknown` before one is accepted in the current source generation.
`collection_interval_s=60` is the gateway collection cadence, not the summary
interval. The next heartbeat reports previous-flush `delivery_failed_events`
(attempted but unconfirmed by the deadline) and `delivery_dropped_events`
(never attempted). These are bounded summary-event counts, not lost-operation
counts or proof of a definite server rejection. Late confirmations do not
revise them. Snapshots and source changes reset these loss counters, and the
heartbeat carrying the loss report can itself be lost.

Collector health and empty windows are not zero-error populations. Show latest
Scarf receive time alongside collector age; a stale heartbeat is not current
freshness. Rates must use summed operation failures divided by summed
completions, excluding separate authentication attempts; zero completions
makes a rate undefined. Compare equal complete UTC receive-time periods with
identical account/package, schema, release, platform, and architecture filters.
Release, container OS, and architecture are reliable payload dimensions;
neither SDK nor feature adoption can be inferred. Activity and freshness are
not counts of unique people, customers, or installations.

Native string-value frequencies count summary events, not numeric error totals
or weighted failure rates. Deduplicate exported rows by Scarf event ID, not
approximate source `window_start`. Setup and metric definitions are in the
[collector README](telemetry/README.md).

---

## 3. Data we do not collect

The default launch/liveness emitter never reads the following application
data. Neither usage path exports it. The optional receiver's temporary access
to existing OTLP labels is explicitly distinguished below:

- **Database contents.** No document, field name, field value, or any other
  stored data.
- **Queries.** No filter, aggregation pipeline, command, or argument.
- **Names chosen by users.** No database, collection, index, or user name is
  exported. The optional receiver temporarily sees namespace/resource labels
  during OTLP decoding, then immediately discards them before retaining counters.
- **Credentials.** No password, connection string, key, token, or certificate.
- **Identifiers.** No IP address, hostname, MAC address, machine identifier,
  user name, or persistent installation identifier is placed in a usage
  transmission. The optional receiver can temporarily see identity-bearing
  resource labels but discards them; it does not retain or export them. See
  Section 3.1 for what the receiving service observes regardless.

### 3.1 Information inherent to any network request

As with any HTTP request, the receiving service observes the network source
address of the connection. This is a property of network communication itself
rather than something the transmitted data contains, and it is unavoidable for
any request that leaves the container.

What Scarf derives from that address, what it stores, and for how long are
determined by Scarf and governed by its
[privacy policy](https://about.scarf.sh/privacy-policy). This statement
describes the behavior of this software and cannot characterize Scarf's
internal handling. Operators should be aware that Scarf's services include
deriving organization-level information from network addresses, so the source
address of a deployment should not be assumed to be anonymous once received.

For the optional summary dashboard, the project does not retain transport
source-IP or identity fields from Scarf's exported raw data. This restriction
on the project's dashboard data does not prevent Scarf itself from seeing the
connection's source IP or change Scarf's own handling of it. No such fields
or enrichment are added to the bridge payload.

An operator who does not want the source address of their deployment observed
by Scarf should disable collection under [Section 6](#6-your-choices) or direct
transmissions to their own endpoint under
[Section 4.2](#42-the-provider-is-not-a-dependency).

---

## 4. Third-party involvement

### 4.1 Relationship

The DocumentDB project decides what the software transmits, when it is
transmitted, and the default destination. Transmissions are sent to
**[Scarf](https://scarf.sh)**, a third-party analytics provider, which receives
and stores them.

Scarf is a service provider used by this project. It is not a sponsor, partner,
or affiliate of this project. Naming it here is a disclosure: an operator is
entitled to know which party receives a transmission before deciding whether to
permit it.

This statement describes the behavior of this software. It does not describe,
and cannot constrain, how Scarf handles what it receives; that is governed
solely by Scarf's [privacy policy](https://about.scarf.sh/privacy-policy).
Operators who require specific guarantees about that handling should read that
policy, and if it is not acceptable use the controls in
[Section 6](#6-your-choices) or
[Section 4.2](#42-the-provider-is-not-a-dependency).

### 4.2 The provider is not a dependency

The collection mechanism is **provider-neutral**. The image contains no vendor
software development kit, no vendor library, no API key, and no proprietary
payload format. A transmission is an ordinary HTTP GET request: five URL query
parameters for the default events, or those base fields plus the allowlisted
summary fields in Section 2.3 for the optional bridge.

The default emitter's destination is configurable through
`DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT`, including an operator's own HTTP GET
receiver. The optional bridge also requires its configured destination to use
HTTPS for remote destinations; plaintext HTTP is permitted only to literal
loopback addresses for local test collectors. An operator can keep collection within
their own infrastructure by configuring an appropriate receiver rather than
using Scarf.

### 4.3 Disclosure of data

The DocumentDB project does not sell, rent, or trade the data described in
Section 2, and does not itself transfer it to any further party except where
required by law.

Scarf's onward disclosure of what it receives is governed by its
[privacy policy](https://about.scarf.sh/privacy-policy) rather than by this
statement. That policy permits disclosure in circumstances including its own
vendors and subprocessors, corporate affiliates, and the transfer of its
business. This statement cannot and does not restrict those terms. An operator
who does not accept them should disable collection under
[Section 6](#6-your-choices) or direct transmissions to their own endpoint
under [Section 4.2](#42-the-provider-is-not-a-dependency).

The project may publish or discuss aggregate figures derived from this data,
such as counts by release version or platform. The project does not publish
figures that name or single out an individual installation or organization.

### 4.4 Access within the project

Access to telemetry reports is limited to authorized project participants who
require it for project governance, maintenance, compatibility planning, or
adoption analysis. Under the project's [governance charter](../GOVERNANCE.md)
that means the Technical Steering Committee and the maintainers it recognizes,
together with any further participants the Technical Steering Committee
authorizes for one of those purposes.

The same access restriction applies to optional aggregate summaries and any
exports of those summaries.

Access is not granted for any other purpose, and the project does not
redistribute the reports outside that group beyond the aggregate figures
described in Section 4.3.

---

## 5. Retention

Data received by Scarf is retained in accordance with Scarf's policies for this
project's account. Retention is not configured, extended, or controlled by the
container image, and this statement does not set a retention period.

The optional bridge keeps bounded counters and short-lived replay fingerprints
in process memory only. They are not persisted as a local event history. This
does not set or shorten Scarf's retention of requests it receives. The project
dashboard excludes transport source-IP and identity fields as described in
Section 3.1.

---

## 6. Your choices

### 6.1 Disabling collection

Any one of the following disables collection in full:

```bash
docker run ... documentdb --disable-usage-telemetry
docker run -e DOCUMENTDB_USAGE_TELEMETRY=false ... documentdb
docker run -e NO_ANALYTICS=1 ... documentdb
docker run -e DO_NOT_TRACK=1 ... documentdb
```

When you disable collection, the default emitter exits immediately. No default
emitter background process runs and no usage request is made. The optional
bridge also requires enabled usage collection, including the resolved CLI
choice; default enablement cannot override an opt-out. The bundled collector
is not started when collection is disabled. Independently configured
operator operational telemetry is not disabled by these usage controls.

The image includes the bridge for both plain container and Compose startup. Set
`DOCUMENTDB_ERROR_TELEMETRY=false` to disable summaries without disabling the
two launch/liveness events. Set `DOCUMENTDB_USAGE_TELEMETRY=false`,
`NO_ANALYTICS=1`, or `DO_NOT_TRACK=1` in the Compose environment to disable both
paths. Recreate the database container after changing these settings. The disabled
collector does not start, bind a receiver, or send events. Unsetting
`DOCUMENTDB_ERROR_TELEMETRY` restores default-on behavior; an empty or malformed
value disables summaries. No metrics configuration owned by the operator is
replaced.

### 6.2 Opt-out variables

`NO_ANALYTICS` is this project's opt-out variable. `DO_NOT_TRACK` is a
cross-project convention honored by many independent tools. Either one takes
precedence over every other setting, including an explicit instruction to
enable collection.

### 6.3 Accepted values

All controls accept ordinary spellings, case-insensitively. `false`, `0`, `no`,
`off`, and `disabled` indicate off; the corresponding values indicate on.

An unrecognized value always resolves to collection being **disabled**:

- For `DOCUMENTDB_USAGE_TELEMETRY` and `--usage-telemetry`, a value that cannot
  be interpreted produces a warning and is treated as off.
- For `NO_ANALYTICS` and `DO_NOT_TRACK`, the presence of
  the variable is itself the instruction. Only an explicit off spelling permits
  collection. Every other value is honored as an opt-out, including a value
  that cannot be interpreted and a value carrying stray whitespace, such as
  `NO_ANALYTICS=1 ` originating from an environment file.

Disabling collection can never prevent the container from starting.

### 6.4 Automated environments

The current emitter treats a nonempty `CI`, `GITHUB_ACTIONS`, or `TF_BUILD` in
**the container's own environment** as a signal not to collect. Any nonempty
value, even `false`, excludes collection; an empty value such as `CI=` does
not. Explicitly disable usage collection
in pipelines rather than relying on empty CI markers.

The bundled collector inherits these exclusions and the standard opt-outs;
the resolved database startup consent must also permit bridge export.

This is not automatic for containers. `docker run` does not forward variables
from the host, so a continuous integration system that sets `CI` on the runner
does **not** set it inside the container. If you want to rely on this behavior,
forward the variable explicitly:

```bash
docker run -e CI ... documentdb
```

Otherwise, disable collection directly, which is the clearer option in a
pipeline:

```bash
docker run -e DOCUMENTDB_USAGE_TELEMETRY=false ... documentdb
```

---

## 7. Requests concerning collected data

Requests regarding data collected under this statement, including requests for
deletion, may be directed to the project through
[the project's issue tracker](https://github.com/documentdb/documentdb/issues)
or the contact listed in [SECURITY.md](../SECURITY.md).

Please note the practical limits on such a request. The transmitted fields
(Section 2) contain no identifier, so they cannot by themselves distinguish one
deployment from another. Scarf does, however, receive the network source
address of each request (Section 3.1), and what it retains and can act on is
determined by Scarf.

Whether the events behind a particular request can be located and deleted
therefore depends on Scarf's retention and its capabilities, not on this
software. The project will pass such a request to Scarf and relay its response.
Neither the container image nor the project holds a record that maps an
installation to its events.

---

## 8. Configuration reference

| Purpose | Environment variable | Flag | Default |
|---------|----------------------|------|---------|
| Enable or disable collection | `DOCUMENTDB_USAGE_TELEMETRY` | `--usage-telemetry <true\|false>`, `--disable-usage-telemetry` | `true` |
| Collection endpoint | `DOCUMENTDB_USAGE_TELEMETRY_ENDPOINT` | not applicable | the default collection route |
| Liveness interval, in seconds | `DOCUMENTDB_USAGE_TELEMETRY_INTERVAL_S` | not applicable | `3600` (minimum `60`) |
| Opt-out variables | `NO_ANALYTICS`, `DO_NOT_TRACK` | not applicable | unset |
| Metrics-summary bridge | `DOCUMENTDB_ERROR_TELEMETRY` | none; advanced environment control, not a settings-registry entry | enabled in the image when usage collection is enabled, for plain container and Compose startup |

---

## 9. Operational guarantees

For the **default launch/liveness emitter**, the implementation and its tests
cover the following properties:

- **Delivery is outside the request path.** Each transmission is an
  independently backgrounded request with a three-second timeout whose output
  is discarded. Endpoint availability is not a database-startup prerequisite.
  This is not a promise of zero CPU, memory, or network overhead.
- **Emitter failures are nonfatal.** An invalid interval or an uninterpretable
  control value produces a warning and a safe fallback rather than a startup
  failure.
- **Emitter lifetime follows the container.** The entrypoint starts the emitter
  and terminates it through the shutdown handler that stops the database and
  gateway. This does not guarantee delivery of a final event.
- **Default payload construction is auditable.** The default mechanism is
  contained in [scripts/usage_telemetry.sh](scripts/usage_telemetry.sh), including
  the function that constructs its five-field query string.

The **bundled collector** has a separate receiver, aggregator, and HTTPS
export path described in the [collector README](telemetry/README.md). Enabling
it also enables the gateway's existing metrics exporter to loopback, which
incurs metrics/export work; zero effect on gateway performance or client latency
is not guaranteed. Receive sizes, counters, replay memory, and request timeouts
are bounded as described in Section 2.3. Configuration conflicts leave it
inactive rather than replacing an operator's exporter. Delivery and collector
shutdown are best effort. The entrypoint allows at most ten seconds for collector
shutdown; a collector failure does not stop the database or change database
health. It is not restarted until the container restarts. Failed batches are
dropped without retry, and no new
gateway drain guarantee is provided. Crashes, races, and final-window loss can
make summaries incomplete. Tests and live-image validation have distinct scopes;
this statement does not assert that a dashboard or every image has been validated.

---

## 10. Changes to this statement

Material changes to what is collected, to the purpose of collection, or to the
parties involved will be reflected in this statement and recorded in the
project's changelog. The effective date at the top of this document indicates
when it was last revised.
