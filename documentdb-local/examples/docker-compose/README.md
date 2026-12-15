# Running DocumentDB Local with Docker Compose

A ready-to-use `docker compose` setup for the
[`documentdb-local`](https://github.com/documentdb/documentdb) image, with a
container health check, persistent storage, and readiness gating for dependent
services.

The stack includes default-on usage and metrics-summary collection. Read the
[privacy statement](../../PRIVACY.md) and [opt-out controls](#operation-and-error-summaries)
before startup. The metrics collector ships inside the database image; no
companion container or local build is required.

### Index creation latency

On a fresh or existing volume, the image shortens both bundled index-build cron
jobs from two seconds to one and sets `documentdb.indexBuildScheduleInSec` to `1`.
It does this only if the setting is still at its default and the pair of jobs is
unchanged. If a numbered `documentdb_index_build_task_` job was added, removed,
disabled or edited, the image leaves the schedule and setting alone. Jobs
outside that naming scheme are not changed.
Gateway-only startup does not tune the external database. The interval is not
a deadline: building the index takes time, and the standalone gateway checks
completion immediately and then at one-second intervals by default.

## Quick start

You need `docker` and [`mongosh`](https://www.mongodb.com/docs/mongodb-shell/)
on the host; the credential one-liner below also uses `openssl` (any random
generator works in its place).

```bash
cd documentdb-local/examples/docker-compose

# 1. Generate credentials for this run: a fresh secret every time rather
#    than one committed to a file. Docker keeps them in the container's
#    configuration, where `docker inspect` shows them.
export DOCUMENTDB_USERNAME=appuser
export DOCUMENTDB_PASSWORD="$(openssl rand -base64 24)"

# 2. Start DocumentDB from a freshly pulled image. The pull matters: plain
#    `up` keeps whatever :latest you already have, and an image from before
#    the health probe shipped reports no health at all (see below).
docker compose pull
docker compose up -d

# 3. Wait for it to report healthy
docker compose ps
# NAME                        ...   STATUS
# docker-compose-documentdb-1 ...   Up 45 seconds (healthy)

# 4. Connect (from the host), using the credentials generated in step 1.
#    mongosh asks for the password; `echo "$DOCUMENTDB_PASSWORD"` prints it.
mongosh "mongodb://localhost:10260/?tls=true&tlsAllowInvalidCertificates=true" \
    --username "$DOCUMENTDB_USERNAME"
```

On Windows, after the `cd`, replace steps 1 and 2 with the block below in
PowerShell (5.1 or 7). It stops at the first error instead of starting the
stack with a bad password.

```powershell
& {
    $ErrorActionPreference = 'Stop'
    # A missing docker sets no exit code, so the checks below would not see it.
    $null = Get-Command docker
    $bytes = [byte[]]::new(24)
    [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
    $env:DOCUMENTDB_USERNAME = 'appuser'
    $env:DOCUMENTDB_PASSWORD = [Convert]::ToBase64String($bytes)
    # docker prints progress on stderr, which some hosts (ISE) turn into errors.
    $ErrorActionPreference = 'Continue'
    docker compose pull
    if ($LASTEXITCODE -ne 0) { throw 'docker compose pull failed' }
    docker compose up -d
    if ($LASTEXITCODE -ne 0) { throw 'docker compose up failed' }
}
```

Step 3 is the same. For step 4, connect with the line below; `mongosh` asks
for the password, and `$env:DOCUMENTDB_PASSWORD` prints it:

```powershell
mongosh "mongodb://localhost:10260/?tls=true&tlsAllowInvalidCertificates=true" --username $env:DOCUMENTDB_USERNAME
```

`docker compose` reads both variables from your environment and aborts with a
clear error before creating anything if either is unset, so an unconfigured
stack cannot silently come up on the image's well-known default credentials.
The check applies to *every* compose command, including `down` — so to tear
down the stack from a shell where the variables are no longer set, pass
placeholders (they are not used for anything):

```bash
DOCUMENTDB_USERNAME=x DOCUMENTDB_PASSWORD=x docker compose down -v
```

In a PowerShell window where the variables are gone, set the placeholders
and remove them afterwards, so a later `up` cannot start on them:

```powershell
$env:DOCUMENTDB_USERNAME = $env:DOCUMENTDB_PASSWORD = 'x'
try { docker compose down -v } finally {
    Remove-Item Env:DOCUMENTDB_USERNAME, Env:DOCUMENTDB_PASSWORD
}
```

Pick any username that does not start with a reserved role prefix —
`documentdb`, `citus`, `pg` or `internal_role`, matched case-insensitively.
The gateway would refuse such a name at authentication time, so the container
rejects it at startup rather than coming up with a login that can never work.

To change the password, export the new one and run `docker compose up -d`
again: that recreates the container, which resets the user's password on boot
and keeps the data (`docker compose restart` keeps the old one). Every boot
does this, so a password changed from a client is reset at the next start; to
manage it from a client, replace the `PASSWORD` line with
`CREATE_USER: "false"` (`--create-user false`) once the user exists. To start
from scratch instead, tear it down with `docker compose down -v` (which also
clears the data volume; use the placeholder form above if the variables are
gone) and repeat steps 1 and 2.

`docker inspect` shows a password passed as `PASSWORD`. To keep it out, put
it in a file the container's user can read and replace the `PASSWORD` line
with a Compose secret:

```yaml
services:
  documentdb:
    environment:
      PASSWORD_FILE: /run/secrets/documentdb_password
    secrets:
      - documentdb_password
secrets:
  documentdb_password:
    file: ./documentdb_password.txt
```

Compose does not notice a change to that file: after editing it, run
`docker compose up -d --force-recreate` to apply the new password.

To move to a newer release, `docker compose pull && docker compose up -d`
keeps the volume, and the container updates the extensions on it at start.
Going back to an older image on the same volume is not supported; see
[After upgrading](../../../packaging/README.md#after-upgrading).

## Operation and error summaries

The image starts a [bundled metrics collector](../../telemetry/README.md)
and enables allowlisted operation, error and authentication summaries unless
you opt out, whether started with Compose or plain `docker run`. It does not
inspect query/document payloads or replace an operator's metrics exporter.
Read the [privacy statement](../../PRIVACY.md) before starting the stack.

Set `DOCUMENTDB_USAGE_TELEMETRY=false`, `NO_ANALYTICS=1`, or `DO_NOT_TRACK=1`
in the Compose environment before startup to disable both launch/liveness and
summary collection. To disable only summaries, set
`DOCUMENTDB_ERROR_TELEMETRY=false`. Recreate the database container after changing these
settings. A disabled collector does not start, bind a receiver, or send
events. CI markers are forwarded by this Compose setup and suppress collection
when nonempty. The same controls work with `docker run -e NAME=value`.

## The health check

The image ships a built-in health probe at
`/usr/local/bin/documentdb-healthcheck` (source:
[`documentdb-local/scripts/healthcheck.sh`](../../scripts/healthcheck.sh)),
so this compose file needs no `healthcheck:` block. The probe reports
healthy only when all of the following hold:

> **Image requirement:** the probe ships with the image, so `:latest` reports
> health only from the first release that contains it. On an older image the
> container has no health state, and anything gated on `service_healthy` —
> including the `wait-for-healthy` service below — cannot start. The
> `docker compose pull` in step 2 exists for exactly this reason: plain `up`
> does not re-pull an image you already have.

1. **Startup completed** — the entrypoint publishes its resolved runtime
   settings to `/tmp/documentdb-local-runtime.env` only after initialization
   (including sample/custom data seeding) finishes. Services gated on
   `depends_on: condition: service_healthy` therefore never start against a
   database that is still initializing. After a *failed* custom seed, a
   restarted container comes up without re-running the scripts but keeps
   reporting unhealthy; see "Seeding data".
2. **PostgreSQL accepts connections** on `localhost`, where the gateway in
   this image always dials it. This is probed whether PostgreSQL runs inside
   this container (the default) or is started externally and shared into its
   network namespace — a TLS handshake alone cannot see a dead backend.
3. **The gateway completes a TLS handshake** on the DocumentDB port. The
   gateway serves TLS in every `tlsMode`, so the probe is valid in all modes.

Because the probe reads the entrypoint's published state, it automatically
tracks a non-default port whether you set it via the `DOCUMENTDB_PORT`
environment variable or the `--documentdb-port` CLI flag.

Default timings (override with a `healthcheck:` block if needed):
`interval=30s`, `timeout=10s`, `retries=3`, `start_period=600s`. The start
period absorbs a slow first boot — initdb on a cold volume, plus the
entrypoint's own up-to-600s wait for PostgreSQL: failing probes during it do
not count toward `retries`, so a normally slow boot is not flagged while
`depends_on: condition: service_healthy` waits. (During that startup wait, a
dependency that does turn unhealthy aborts the dependent's startup; Compose
does not monitor health after the dependent is running.) The start period is
a budget, not a guarantee — a boot that takes even longer can outrun it, for
example very large custom seed scripts or a `DOCUMENTDB_PG_READY_TIMEOUT`
raised past 600s (the baked-in start period cannot track that variable), so
give such workloads a larger `start_period` via the override block. A fast boot is not delayed: a probe
that succeeds during the start period marks the container healthy without
waiting the period out.

To inspect health status and the probe's last output (drop the `| jq` if you
don't have it installed):

```bash
docker inspect --format '{{json .State.Health}}' <container> | jq
```

## Waiting for DocumentDB in your own services

Add a `depends_on` condition to any service that needs the database:

```yaml
services:
  my-app:
    depends_on:
      documentdb:
        condition: service_healthy
```

The `wait-for-healthy` service in [`docker-compose.yml`](docker-compose.yml)
is a runnable example of exactly that — it blocks until the health check
passes, then exits:

```bash
docker compose run --rm wait-for-healthy
```

Swap in your own image and command to turn it into your application service.

Inside the compose network, connect to `documentdb:10260` (the service
name), with `tls=true&tlsAllowInvalidCertificates=true` — the emulator's
auto-generated certificate is self-signed. Pass the credentials to your
service the same way this file does, via the environment, so they stay out of
your compose file and out of your image.

## Data persistence

Data lives in the named volume `documentdb-data`, mounted at `/data`, and
survives `docker compose down` / `up`. To start over from scratch (which
also re-runs data initialization):

```bash
docker compose down -v
```

Like every compose command here, this needs the two credential variables set
in the shell — use the placeholder form from the quick start if they are
gone.

## Seeding data

- **Built-in sample data:** add `INIT_DATA: "true"` to the `environment:`
  block to load the sample `StoreData` database on first boot.
- **Your own scripts:** uncomment the `./init-data:/init_doc_db.d:ro` volume
  in `docker-compose.yml` and put `.js` files (run with mongosh, in
  alphabetical order) in `./init-data/`.

Each seeding path runs on the first boot of a fresh data volume and is
skipped on later boots once it succeeded. On failure the container exits,
and the two paths then differ: a failed **custom** seed is *not* retried on
restart — the scripts may have partially applied and are not assumed
idempotent, so the container comes back up without them but reports
unhealthy until you recreate the volume or remove the init scripts; a
failed **sample-data** seed is retried on every boot until it
succeeds. Either way, recreate the volume (`down -v`) to re-seed from
scratch.

## Changing the port

To publish a different host port, change only the host side of the mapping
(e.g. `"127.0.0.1:27017:10260"`). To change the port inside the container,
set `DOCUMENTDB_PORT` in the `environment:` block and make the container
side of the mapping match it — the health check picks up the new port
automatically.

The mapping binds to `127.0.0.1` on purpose: Docker's port publishing
bypasses host firewalls such as `ufw`/`firewalld`, so an unprefixed mapping
would expose the emulator to your local network. Remove the `127.0.0.1:`
prefix only if that is what you want.
