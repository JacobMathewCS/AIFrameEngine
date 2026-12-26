# GPU identity and paint-marker diagnostics

Independent MSVC x64 / Windows SDK project. This does not enable the resident
compositor or link DirectML, ORT, or a model. From the checkout root:

```powershell
$out = Join-Path $env:TEMP 'afe-diagnostic-build'
cmake -S experiments/gpu_resident/diagnostic -B $out -A x64
foreach ($config in 'Release','Debug') {
    cmake --build $out --config $config
    ctest --test-dir $out -C $config --output-on-failure
}
```

CTest is CPU-only. Optional local inventory for the specific NVIDIA test fixture:
`& "$out\Release\AdapterInventory.exe" --inventory-10de-2520`.
It requires exactly one local hardware candidate, maps the DXGI LUID to a
PCI address, and prints the name followed by a line of decimal fields:
vendor, device, subsystem, revision, packed driver version, LUID low (unsigned),
LUID high (signed), bus, device number, function. Treat this as local evidence,
not a stable serial number or authorization. Do not publish device records.

Before using a pin, independently compare the PCI address and identifiers with
the present device instance and vendor inventory. Bind those records, the boot,
driver and both LUID halves to a new reviewed manifest. Reject any drift;
never replace a failed pin with whatever the enumerator just returned. The
header checks support a separate renderer/compute/configuration probe. This
standalone inventory does not create either Direct3D device or a session.

The CPU marker fixture encodes a bootstrap image (0) and six paints (1-6)
as complementary strips of 8x8 cells. Decode a 64x16 BGRA8 region using its
actual row pitch. Reject unknown or damaged patterns. A marker indicates only
the sampled fixture region, not the timestamp's validity, whole-frame pixel
correctness or proof of display. Never use a marker to recover rejected timing
samples. The isolated marker readback is not a production rendering path.