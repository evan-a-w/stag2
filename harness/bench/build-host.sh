#!/usr/bin/env bash
set -euo pipefail
source bootstrap/pins
root=$(cd "${STAG_ROOT:?Set STAG_ROOT to the built Stag 1 checkout}" && pwd)
test "$(git -C "$root" rev-parse HEAD)" = "$stag"
git -C "$root" diff --quiet HEAD --
ulimit -v "${BENCH_KB:-5000000}"
out=${1:?Provide a fresh directory for the reference checkout}
mkdir -p "$(dirname "$out")"
mkdir "$out"
git -C "$root" archive "$stag" | tar -x -C "$out"
cp -R harness/bench/host "$out/measure"
cd "$out"
timeout 900 dune build -j "${BENCH_JOBS:-4}" measure/measure.exe lib/jit/runner/stag_jit_runner.so
