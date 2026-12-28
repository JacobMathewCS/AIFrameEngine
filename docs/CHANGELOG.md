# Changelog

Record changes under **Unreleased** until the owner approves a release.
Keep previous entries when adding new ones. See the [contribution guide](../CONTRIBUTING.md).

## Unreleased

### 2026-12-28 — Validate resident source identity and timing

- Author: Jacob Mathew (@JacobMathewCS) · Branch: `feature/resident-source-controls`
- Added [adapter and snapshot diagnostics](../experiments/gpu_resident/diagnostic/README.md),
  [publisher controls](../experiments/gpu_resident/source_controls/README.md) and
  shared source timing checks to reject mismatched devices, stale frame pairs
  and completion tickets from the wrong publisher.
- Checks: built both standalone projects with MSVC x64. `ProbeTests`,
  `SnapshotTests` and `SourceControls` passed in Release and Debug (6/6).
- Scope: synthetic CPU tests only. The inventory tool was built but not run.
  No live capture, GPU submission or change to the default compositor.

### 2026-12-28 — Document the staging workflow

- Author: Jacob Mathew (@JacobMathewCS) · Branch: `docs/repository-workflow`
- Updated `CONTRIBUTING.md` and started `docs/CHANGELOG.md` to separate
  development review from release approval. The owner merges PRs manually.
- Checks: reviewed the branch example, checked relative links and ran Git
  whitespace checks. No runtime changes or local GPU tests in this PR.
- Scope: documentation only. This does not configure repository protections.
