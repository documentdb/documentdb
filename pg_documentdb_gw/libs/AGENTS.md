# Guidance for Dependency Forks

This file applies to this directory and its descendants. Follow the
[fork admission and stewardship policy](forks.md).

## Before changing a fork

- Read its `FORK.md` and `FORK_METADATA.toml`. Identify the retained source,
  immutable baseline, owner, local patches, exclusions, and validation scope.
- Read applicable upstream contribution instructions, manifests, toolchain,
  formatter/lint configuration, and tests before editing copied code.
- Do not add a new fork without the documented need, maintainer review,
  provenance, license review, ownership, validation, and maintenance/exit plan
  required by the admission policy. Ask when an admission decision is missing.

## Coding and formatting

- Retained upstream source follows upstream coding and formatting conventions,
  not the gateway's cosmetic conventions. Do not run parent-project formatters
  or broad cleanup tools across fork source.
- Follow upstream naming, module layout, API design, comment style, and error
  handling. Avoid unrelated refactors, header normalization, and lint-policy
  changes. Gateway-owned integration and stewardship files follow repository
  conventions.
- Make small, reviewable changes. Keep generic fixes suitable for upstream
  separate from local integration; use existing extension points where possible.
- Preserve APIs, feature/platform support, error behavior, cancellation, buffer
  ownership, and resource limits unless the requested change requires otherwise.
  Document intentional changes and add focused regressions.
- Do not hide failures with silent fallbacks, weakened tests, or broad lint
  suppressions. Justify and validate changes to unsafe code, concurrency,
  allocations, or hot-path behavior.
- Upstream style is not an exemption from security, licensing, correctness,
  validation, or authorization requirements. Preserve upstream notices and
  licenses; do not publish retained packages under upstream names.

## Workspace and dependency boundaries

- Keep copied source under the fork's `crates/` tree and stewardship files
  outside it. Preserve the retained upstream workspace or package structure.
- Do not enroll fork packages in the gateway workspace's `members` list. Use the existing
  dependency/patch mechanism and exclusions where needed; keep gateway-wide
  formatting sweeps out of copied code.
- Point path dependencies at package directories, not virtual workspace roots.
  Keep feature selection and affected lockfiles consistent across consumers.
- Do not modify Cargo-managed registry or Git checkouts as a deliverable.

## Updating and validating

- Inspect local changes before updating a snapshot. Never replace them blindly
  with upstream files or a branch tip; select and record an immutable revision.
- Update both provenance files for source, manifest, version, scope, or patch
  changes. Classify divergence as `upstream-first`, `upstream-candidate`, or
  `local-only`; verify references before claiming an upstream backport.
- Use upstream validation commands and valid feature combinations, then the
  affected gateway consumer checks. Do not substitute parent formatting rules
  for the fork's own checks or assume `--all-features` is supported.
- Validate behavior after the final edits and support performance claims with
  comparable measurements. For provenance-only edits, check metadata, package
  versions/paths, licenses, and links without rebuilding unchanged product code.
- Report failures and unavailable test environments. Do not claim compatibility
  from compilation alone, or commit, push, or publish without authorization.
