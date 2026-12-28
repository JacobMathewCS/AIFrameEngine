"""Bounded capture ownership fatal-policy tests, no inference or live capture."""
import subprocess
import sys

for mode in ('--unreleased', '--retained-timeout'):
    child = subprocess.run([sys.argv[1], mode], capture_output=True, text=True, timeout=10)
    if (child.returncode & 0xffffffff) != 0xA1F00002:
        raise RuntimeError(f'{mode}: unexpected exit {child.returncode}: {child.stderr}')
    if child.stdout.splitlines() != ['capture_fatal_ready=1']:
        raise RuntimeError(f'{mode}: missing readiness or unexpected unwind: {child.stdout!r}')
print('PASS resident_capture_fatal_children=2 model_runs=0')