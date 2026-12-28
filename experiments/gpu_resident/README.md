# GPU-resident frame-generation experiment

Standalone correctness prototype, **not integrated into the compositor**. The root
build does not enable or deploy this code. Original project code is covered by the
repository MIT license; SDKs and model weights are provisioned separately.

The path snapshots a D3D11 frame pair, resizes and packs model inputs on the GPU,
runs DirectML with resident input/output buffers, checks field finiteness, and
reconstructs into a shared D3D11 output texture. Inference fields are 576 x 320;
reconstruction can retain the original capture resolution.

No pixel or flow-field data is transferred through CPU memory inside the candidate
path. This is **not literally copy-free**: GPU-local snapshot, compact-image and
buffer-to-texture copies remain, as does a four-byte finite-status CPU readback.
The normalizer uploads a constant lookup table, not frame pixels.

## Build the isolated library

Use Windows x64, MSVC, a recent Windows SDK, and CMake 3.25 or newer. Provision
matching ONNX Runtime DirectML headers, import library and runtime DLLs using the
repository's dependency instructions. No dependency downloads happen here.

From the repository root in PowerShell:

```powershell
$root = (Get-Location).Path
cmake -S "$root\experiments\gpu_resident" -B "$root\build-gpu-resident" -A x64
cmake --build "$root\build-gpu-resident" --config Release
cmake --build "$root\build-gpu-resident" --config Debug
```

Set `-DAIFRAME_ORT_ROOT=<absolute SDK directory>` if the matching `include/` and
`lib/` files live outside the checkout. No weights or SDK binaries are included.

## Ownership and integration limits

- Single worker, single-use jobs and exclusive D3D11 immediate-context access.
- Both preprocessing and reconstruction use producer-owned snapshots of the same
  pair. Caller captures must remain ready and immutable until producer completion.
- Dependencies retain command resources, session, inputs and outputs through
  retirement. A timeout is not cancellation. Do not destroy a pending job.
- NaNs and infinities reject publication. The finite check can be submitted and
  polled separately. The bounded blocking wrapper remains available. A timeout
  leaves the job pending, not safe to destroy.
- The split texture handoff separates reconstruction from renderer consumption.
  Keep dependencies alive through the final queue join and retirement, not just
  the earlier output fence. Retry a failed signal, never the draw callback.
- These are isolated primitives, not a running capture or presentation loop.
  Do not use the test driver's blocking waits as a compositor scheduling policy.

`interop/baseline/` contains first-party resize, packing and reconstruction
references so tests do not silently change with the production renderer. It is
not a bundled third-party SDK. Keep reference changes separate from candidate
changes when interpreting parity results.

## Frame ownership and shutdown

`ResidentFrameJob` keeps the source pair, inference dependencies and output
alive across the GPU queues. Only one thread may operate on a job at a time.
The renderer submits the source work and transfers ownership through a
single-job mailbox. Queued, working and returned jobs share that one slot.
Pending polls do not repeat inference. The renderer rechecks the deadline and
generation before publishing a result.

The presentation pool retains jobs for repeated draws. A timeline token holds
identity only, not a GPU view. A full pool refuses a new lease rather than
evicting pending work. On shutdown, stop admission, request worker stop and
revoke leases. Poll until the worker has joined and all owners have drained.
Timeout is diagnostic; it never grants permission to release a submitted job.
The tests exercise device-loss classification, not physical device removal or
in-process recovery.

## Capture snapshots and display ownership

The standalone build now uses the repository's `src` and `tests` directories.
With tests enabled, CMake also requires Python 3 to check fatal exits in two
bounded child processes. No window or game selection is part of these tests.

`ResidentCapturePool` makes an immutable GPU-local copy of a cropped BGRA8
texture. The renderer retains the acquisition owner until GPU completion, and
accounts for each snapshot until its last handle and pending work are gone.
`ResidentCaptureBridge` accepts ordered pairs from the same pool. Real display
frames can hold a snapshot handle; generated frames use presentation leases.
Submitting a draw does not commit the timeline or prove that a frame was shown.

Stop admission and drain submitted jobs before releasing the pool. Call `Begin`,
drop outstanding aliases and poll until `Release` succeeds. Destroying an
unreleased pool or exceeding its drain budget terminates the process rather
than unwinding outstanding GPU work. This is not device recovery.

## Optional shader reuse

Configure the standalone build with `-DAIFRAME_PACK_SHADER_REUSE=ON` and/or
`-DAIFRAME_RECONSTRUCTION_SHADER_REUSE=ON` to reuse compiled CPU bytecode for
the corresponding fixed shaders. Both options default to OFF. Shader bytecode
is not a texture cache: mutable job resources still have their own lifetimes.
Finite-check pipeline state is scoped to a provider, not shared across devices.

## Safety checks (no model inference)

Unless `BUILD_TESTING=OFF`, CTest runs shader-cache and CPU timing tests,
WARP synthetic finite/publication and split handoff checks, and a missing-mode
rejection. Timing tests exercise CPU markers, not GPU durations or displayed FPS.
Hardware safety is separately opt-in and intentionally restricted to the tested
NVIDIA device ID `10de:2520`; other GPUs fail that gate rather than silently falling
back. The library itself does not contain that test-only adapter restriction.

```powershell
ctest --test-dir "$root\build-gpu-resident" -C Release --output-on-failure
ctest --test-dir "$root\build-gpu-resident" -C Debug --output-on-failure
python -B -m unittest discover -s "$root\experiments\gpu_resident" -p 'test_*.py' -v
```

Python 3.11 or newer is required for the standard-library-only artifact auditor.
Enable hardware safety with `-DAIFRAME_GPU_HARDWARE_SAFETY=ON` when configuring a
fresh build. Each safety run exercises 80 finite cases and two publication cases,
including original-pair snapshot ownership, without creating a model session.
CTest timeouts bound the process; they do not prove safe in-process cancellation.

## Explicit model gate

Model inference is never part of CTest. The executable accepts the explicit mode
`--execute-fp16-combined`, an absolute model filename, and its independently
verified lowercase SHA-256. It rejects a missing/invalid hash before GPU creation,
loads at most 64 MiB, and uses the exact hashed byte snapshot for session creation.
Only use a trusted, self-contained flow/mask export: `img0` and `img1` must be FP32
RGB NCHW `[1,3,320,576]`; `flow_mask` must be FP32 `[1,5,320,576]`.
The FP16 designation refers to internal model arithmetic, not its external tensors.
The generic hash argument verifies identity, **not internal FP16 conversion**;
establish that separately for any supplied model. No weights are distributed here.

Run only after reviewing the model/runtime provenance and choosing a fresh, empty
artifact directory outside the checkout. Bound the process externally and record
exit status and timeout. The gate attempts three fixture pairs, with at most six
inference calls total (CPU-I/O baseline plus resident candidate per pair). There is
no automatic retry or tolerance relaxation. Preprocessing is bit-exact; field
error is `abs(actual-reference)/(1+abs(reference)) <= 1e-4`; reconstructed pixels
allow at most one code value; the shared draw must be byte-exact. Native fixture
output is 1920 x 1080. Test-only CPU readbacks are not part of the candidate path.

`audit_combined.py` takes an artifact directory and a new JSON output filename.
It checks all 18 saved field/pixel files without executing native code or inference.
It detects changes during auditing and records relative artifact hashes. This is
a numerical audit, **not** verification of execution provenance, preprocessing,
runtime identity or the six-run limit. Preserve the execution log and independently
pin the executable, model, runtime and source when collecting evidence. Neither
raw evidence nor local machine paths belong in a commit.

## Evidence boundaries

The preceding scratch collection passed Release/Debug safety checks and a bounded
three-pair FP16 hardware run. Its independent saved-artifact audit reported zero
field/pixel differences and exact draw handoff for all three pairs. That evidence
is unsealed and applies to the scratch snapshot, not automatically to this portable
build. The portable harness changes model pinning from a local generated header
to an explicit caller-supplied hash. Model inference must not be rerun merely to
audit existing evidence. No speedup, gameplay quality, sustained cadence, broad
hardware portability or production readiness is claimed.