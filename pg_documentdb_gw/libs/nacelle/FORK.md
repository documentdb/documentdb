# DocumentDB Nacelle Fork

This directory contains a pinned local copy of the
[`microsoft/nacelle`](https://github.com/microsoft/nacelle) workspace for
DocumentDB gateway dependency resolution. Nacelle is an experimental Rust/Tokio
library for streaming services.

The upstream workspace lives under [crates/](crates/). Fork stewardship files
remain in this directory. Machine-readable provenance lives in
[FORK_METADATA.toml](FORK_METADATA.toml).

## Source Baseline

The retained workspace was copied from upstream commit
[`1a0486d408c8fab6ec9542f4ff1f46b55cb14a6f`](https://github.com/microsoft/nacelle/commit/1a0486d408c8fab6ec9542f4ff1f46b55cb14a6f),
which declares Nacelle `0.4.0-rc.2`. This commit includes fallible allocation for
incomplete buffered request bodies and reads bounded by the declared body length.

Retained files match that upstream snapshot without content changes. The only
omitted upstream tracked file is `.vscode/settings.json`. There are no local
crate source or manifest patches.

Gateway consumers remain pinned to the previous `0.3.3` source revision,
`d3430cfb3ca76cc8304c0d606db3689636fc45d9`, until their runtime adapters support
the `0.4.0-rc.2` API. The retained workspace is not yet selected by consumers.

This is a selected source snapshot, not a tracking checkout. Package versions
do not replace the pinned commit as the source identity. Provenance is recorded
in [FORK_METADATA.toml](FORK_METADATA.toml), not per-crate `UPSTREAM_COMMIT` files.

## Retained Scope

The [workspace manifest](crates/Cargo.toml) retains all thirteen upstream
workspace packages, including source, tests, benchmarks, examples, stress tools,
documentation, and build support files where present. Gateway feature selection
does not remove unused upstream packages or features from this copy.

The seven library packages are:

| Retained crate | Package version | Package manifest |
| --- | --- | --- |
| nacelle | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle/Cargo.toml) |
| nacelle-codec | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle-codec/Cargo.toml) |
| nacelle-core | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle-core/Cargo.toml) |
| nacelle-http | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle-http/Cargo.toml) |
| nacelle-openssl | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle-openssl/Cargo.toml) |
| nacelle-rustls | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle-rustls/Cargo.toml) |
| nacelle-tcp | 0.4.0-rc.2 | [Cargo.toml](crates/nacelle-tcp/Cargo.toml) |

The six supporting packages have `publish = false` in their upstream manifests:

| Retained package | Package version | Package manifest |
| --- | --- | --- |
| nacelle-examples | 0.0.0 | [Cargo.toml](crates/examples/nacelle-examples/Cargo.toml) |
| nacelle-reference-protocol | 0.0.0 | [Cargo.toml](crates/examples/nacelle-reference-protocol/Cargo.toml) |
| nacelle-proxy | 0.0.0 | [Cargo.toml](crates/examples/nacelle-proxy/Cargo.toml) |
| nacelle-stress-common | 0.4.0-rc.2 | [Cargo.toml](crates/examples/nacelle-stress-common/Cargo.toml) |
| nacelle-stress-test | 0.4.0-rc.2 | [Cargo.toml](crates/examples/nacelle-stress-test/Cargo.toml) |
| nacelle-stress-server | 0.4.0-rc.2 | [Cargo.toml](crates/examples/nacelle-stress-server/Cargo.toml) |

`crates/Cargo.toml` is the virtual workspace manifest. A path dependency on the
`nacelle` facade must point to the package directory [crates/nacelle](crates/nacelle),
not to the workspace directory. The retained manifests remain authoritative for
package dependencies and supported features.

## Publication and Naming Guardrails

The crates retain upstream package names for local dependency compatibility.
Do not publish these vendored copies under upstream package names. This is a
repository policy; the seven library manifests do not set `publish = false`.

Preserve upstream authorship, attribution, and the
[MIT license](crates/LICENSE), also copied to [LICENSE-MIT](LICENSE-MIT) in this
directory. The fork epoch is `documentdb-nacelle-fork-1`.

## Divergence Ledger

| Scope | Local integration |
| --- | --- |
| Workspace placement | Retain the upstream workspace under [crates/](crates/). |
| Editor configuration | Do not retain upstream `.vscode/settings.json`. |
| Gateway dependency declarations and lockfiles | Select retained packages and features for gateway consumers. |
| [FORK.md](FORK.md), [FORK_METADATA.toml](FORK_METADATA.toml), and [LICENSE-MIT](LICENSE-MIT) | Record provenance, maintenance policy, and upstream attribution outside the workspace. |

Future updates must deliberately select an upstream commit, copy workspace
contents into [crates/](crates/), and update the source identity, package versions,
and exclusions in both provenance files. Preserve the distinction between the
workspace manifest and individual package manifests.

If a change introduces local crate patches, document them here and in
[FORK_METADATA.toml](FORK_METADATA.toml), classifying them as `upstream-first`,
`upstream-candidate`, or `local-only`.

## Security and Advisory Monitoring

Monitor upstream releases and advisories for `nacelle`, `nacelle-codec`,
`nacelle-core`, `nacelle-http`, `nacelle-openssl`, `nacelle-rustls`, and
`nacelle-tcp`, together with dependencies used by retained packages.

At minimum, evaluate upstream releases and advisories before release branches
and for any high-severity advisory affecting retained code. Coordinate shared
vulnerabilities with upstream through responsible disclosure. Local-only issues
follow this repository's security process and must not be disclosed publicly
before the appropriate embargo or coordination decision.

## Validation Commands

For changes to retained crate source, manifests, or dependency wiring, run these
from the directory containing `pg_documentdb_gw/` and `pg_documentdb_gw_host/`
(`../../..` relative to this fork directory):

```bash
cargo make --cwd pg_documentdb_gw build
cargo make --cwd pg_documentdb_gw test
cargo make --cwd pg_documentdb_gw lint
cargo make --cwd pg_documentdb_gw_host dev
```

Integration tests require a matching PostgreSQL test environment. Provenance-only
documentation changes require metadata and link checks, not product rebuilds.
