# Changelog

Record changes under **Unreleased** until the owner approves a release.
Keep previous entries when adding new ones. See the [contribution guide](../CONTRIBUTING.md).

## Unreleased

### 2026-12-28 — Retain GPU capture snapshots through bridge retirement

- Author: Jacob Mathew (@JacobMathewCS) · Branch: `feature/resident-capture-pool`
- Added a bounded snapshot pool, capture bridge and display handles to the
  [standalone experiment](../experiments/gpu_resident/README.md). Source
  overwrite and dropped handles must not invalidate pending GPU work.
- Checks: Windows x64 Release and Debug with shader reuse off and on. All
  44 CTest runs and 14 Python tests passed. The optimized Python fatal-exit
  checker accepted one valid control and rejected five invalid controls.
- Scope: synthetic WARP textures only, no live capture or inference. Two
  child processes per configuration intentionally exercised terminal failures.

### 2026-12-28 — Retain resident frame jobs through shutdown

- Author: Jacob Mathew (@JacobMathewCS) · Branch: `feature/resident-frame-jobs`
- Added frame jobs, a single-job mailbox, renderer-owned presentation leases
  and explicit worker shutdown to the [GPU experiment](../experiments/gpu_resident/README.md).
  Rejected or expired frames retain GPU dependencies until retirement.
- Checks: Windows x64 Release and Debug with default settings and with both
  shader caches enabled. All 32 CTest runs and 14 Python tests passed. Each
  WARP run exercised 78 new job, failure, presentation, mailbox and shutdown cases.
- Scope: synthetic tests only. No model inference, gameplay, physical device
  removal or changes to the default compositor.

### 2026-12-28 — Separate GPU validation from texture consumption

- Author: Jacob Mathew (@JacobMathewCS) · Branch: `feature/resident-gpu-pipeline`
- Updated the [standalone GPU experiment](../experiments/gpu_resident/README.md)
  to poll finite results, retain work across the D3D12/D3D11 handoff and retry
  failed signals without repeating a draw. Added optional packing and
  reconstruction shader bytecode reuse and tests for failures and CPU timing.
- Checks: Windows x64 Release and Debug, both with defaults and with both
  shader caches enabled. All 32 CTest runs and 14 Python tests passed.
- Scope: synthetic WARP and CPU tests only. No physical GPU validation,
  model inference, live capture or changes to the default compositor.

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
