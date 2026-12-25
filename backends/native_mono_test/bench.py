"""Compare wall times of equivalent standalone programs, including process startup."""
import pathlib
import statistics
import subprocess
import sys
import time

root = pathlib.Path(sys.argv[1])
expected = None
for name in ("old0", "old2", "bench.mjs", "new0", "new2"):
    args = [root / name]
    if name.endswith(".mjs"):
        args.insert(0, "node")
    samples = []
    for _ in range(8):
        start = time.perf_counter_ns()
        output = subprocess.check_output(args)
        samples.append((time.perf_counter_ns() - start) / 1e6)
        if expected is None:
            expected = output
        if output != expected:
            raise RuntimeError((args, output, expected))
    print(name, output, "median ms", statistics.median(samples[1:]))
