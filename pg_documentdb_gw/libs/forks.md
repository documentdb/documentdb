# Fork Admission and Stewardship

## What is a fork?

A fork starts from a verified, one-to-one copy of the upstream files we retain,
with any subsequent local changes recorded separately. We may retain an entire
upstream workspace or a coherent subset of packages. An unchanged vendored
snapshot follows the same stewardship rules, even when it has no local patches.

These dependencies remain upstream projects, not gateway application modules.
Their architecture, APIs, formatting, coding conventions, toolchains, and release
cadence may differ from the gateway's. Preserve those conventions in retained
source rather than converting it to the parent project's style.

This distinction does not waive security, licensing, correctness, validation,
or change-authorization requirements. Gateway-owned integration and stewardship
files continue to follow repository conventions.

## When a fork is admitted

A new fork requires gateway maintainer review before it becomes a dependency.
The admission record in its `FORK.md` and `FORK_METADATA.toml` must establish:

1. **A concrete need.** Identify the required behavior, defect, compatibility
   constraint, or measured resource/performance problem. Include a reproducer,
   failing test, or other evidence. Preference for different formatting,
   architecture, or naming alone is not a reason to fork.
2. **Alternatives considered.** Explain why an upstream release, configuration,
   existing extension point, consumer-side change, or maintained alternative
   does not meet the need. Prefer an upstream fix when its availability meets
   the requirement; explain why a local copy is necessary.
3. **Verified provenance and licensing.** Record the original repository and
   immutable source commit, package versions, license, retained scope, and
   exclusions. If copying from another fork, also record its repository and
   commit and the original upstream baseline. Keep release tags distinct from
   source revisions. Confirm that copying and modifying the source is permitted
   and preserve required notices.
4. **An accountable owner.** Identify maintainers who accept the testing,
   security monitoring, upstream-update, and merge burden. Record the review
   cadence and how upstream releases and advisories will be evaluated.
5. **A bounded change and integration plan.** Describe local patches, affected
   consumers, dependency resolution, supported feature/platform combinations,
   and publication restrictions. Review transitive dependencies and executable
   build inputs, including build scripts, procedural macros, and native code.
6. **Validation evidence.** Demonstrate the needed behavior and compatibility
   with affected consumers. Use comparable measurements for performance claims.
   Preserve relevant upstream tests and document any unavailable validation.
7. **An update and exit plan.** Describe how to refresh the source without losing
   local changes, roll back a bad update, and return to an unforked dependency
   when the need is resolved. Long-lived forks need an explicit maintenance
   rationale, not an assumption that divergence is free.

Missing ownership, unclear provenance or license rights, unexplained patches,
or an inability to validate the intended use blocks admission.

## Layout and Cargo boundaries

Keep stewardship files outside the copied source tree:

```text
<fork>/
  FORK.md
  FORK_METADATA.toml
  <license files>
  crates/
    <retained upstream workspace or packages>
```

Do not add retained packages to the `members` list in the gateway's `[workspace]`
table as regular application projects. They are dependencies, resolved through the repository's
existing path-dependency or patch mechanism. Use workspace exclusions when
needed to prevent automatic membership, and keep broad gateway formatting or
lint sweeps from rewriting copied source.

Preserve upstream workspace relationships where required. A virtual workspace
manifest is not a package manifest: dependency paths must identify the retained
package directory. Record package paths and versions in the fork metadata and
keep affected consumer lockfiles consistent.

## Fork code etiquette

- Read the fork's provenance and divergence ledger, then its upstream
  contribution guidance, formatting configuration, toolchain, and tests.
- Follow upstream naming, organization, error handling, documentation, and lint
  conventions. Do not reformat, rename, reorganize, normalize copyright
  headers, or rewrite lint policy to make copied code resemble gateway code.
- Make the smallest coherent patch that addresses the need. Avoid unrelated
  cleanup and keep upstream-ready fixes separate from gateway-specific
  integration. Prefer existing upstream extension points when they suffice.
- Preserve public APIs, feature behavior, error semantics, cancellation,
  ownership, and resource-management contracts unless a required change is
  explicitly documented and tested. Surface failures using upstream conventions
  rather than hiding them behind fallbacks or broad suppressions.
- Keep generic improvements suitable for upstream contribution. Preparing a
  patch does not authorize opening a public change request, pushing, or
  publishing it.
- Preserve authorship, license files, and attribution. Retaining an upstream
  package name for local resolution does not authorize publishing our modified
  copy under that name. Enforce the fork's publication policy without assuming
  every copied manifest has `publish = false`.

## Divergence and maintenance

Record each intentional difference from the pinned source in `FORK.md`, with
matching machine-readable provenance in `FORK_METADATA.toml`. Use the existing
change classifications:

| Classification | Meaning |
| --- | --- |
| `upstream-first` | Pursue the change through upstream before local adoption when feasible; record the upstream reference and status. |
| `upstream-candidate` | A generic change retained locally while upstream contribution or acceptance remains pending. |
| `local-only` | A deliberate integration or behavior difference that is not appropriate for upstream. |

Do not label a change an upstream backport without verifying its origin.
Record exclusions and packaging adaptations as well as source patches; do not
describe a modified tree as an unchanged copy.

Source updates must select an immutable revision, compare it with the recorded
baseline, and account for every local patch before copying or deleting files.
Do not overwrite local changes with a moving branch tip. Update provenance,
versions, exclusions, the divergence ledger, and affected lockfiles together.
Reassess whether each patch and the fork itself are still needed.

Monitor upstream security advisories under the retained package identities.
Coordinate shared vulnerabilities through responsible disclosure and follow
repository policy for local-only issues.

## Validation

Use the retained project's toolchain, tests, formatter, and supported feature
matrix for source changes. Do not assume that `--all-features` is valid when
upstream features are mutually exclusive. Then run the required checks for
affected gateway consumers, using the working directories and commands recorded
for the fork. Upstream test success alone does not prove consumer compatibility.

Add focused regression coverage for changed behavior. Do not remove tests,
relax assertions, or suppress diagnostics merely to make integration pass.
Report missing environments and failed checks explicitly. Documentation-only
provenance updates need metadata, version/path, license, and link checks rather
than product rebuilds.

## Existing fork records

- [Deadpool](deadpool/FORK.md)
- [Nacelle](nacelle/FORK.md)
- [tokio-postgres](tokio-postgres/FORK.md)
