#!/usr/bin/env bash
# Run from the Stag 1 development shell with STAG_ROOT set.
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$(cd "${STAG_ROOT:?Set STAG_ROOT to the built Stag 1 checkout}" && pwd)
ulimit -v "${BENCH_KB:-5000000}"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
build="$root/_build/default/bin/stag_build/main.exe"
bash harness/bench/build-host.sh "$out/ref"
export STAG_JIT_LIB="$out/ref/_build/default/lib/jit/runner/stag_jit_runner.so"
timeout 600 "$build" compile --target=js stag2 -o "$out/stag2.mjs"
timeout 600 "$build" compile --target=js bench_runner -o "$out/runner.mjs"
if [[ ${BENCH_NATIVE:-0} == 1 ]]; then
  timeout 900 "$build" compile bench_runner -o "$out/runner.exe"
  set -- --native "$out/runner.exe" "$@"
fi
timeout "${BENCH_SECONDS:-3600}" python3 -B harness/bench/run.py \
  --root "$root" --host "$out/ref/_build/default/measure/measure.exe" \
  --runner "$out/runner.mjs" --compiler "$out/stag2.mjs" "$@"
