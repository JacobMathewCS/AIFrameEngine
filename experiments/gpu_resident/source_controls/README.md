# Cooperative publisher controls

CPU-only, single-threaded test of the sibling diagnostic snapshot gate. The
publisher provides a fresh synthetic image and samples its own clock at
publication. Never wrap a rejected capture in a new publication. These tests
do not capture windows, simulate a clock offset, submit GPU work or enable
the compositor.

Each publication returns a weak ticket to that exact record. A copied ticket
does not keep an image alive. A stale or foreign completion stops the channel
without retiring the pending image. After cancellation, complete the actual
pending record for retirement only, drop any frame aliases and check `Drained()`
before destroying the channel. This is a CPU lifetime model: a ticket is not
evidence that a GPU operation finished.

From the repository root:

```powershell
$out = Join-Path $env:TEMP 'afe-source-controls'
cmake -S experiments/gpu_resident/source_controls -B $out -A x64
foreach ($config in 'Release','Debug') {
    cmake --build $out --config $config
    ctest --test-dir $out -C $config --output-on-failure
}
```