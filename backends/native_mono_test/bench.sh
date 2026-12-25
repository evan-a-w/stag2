#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/../../bootstrap/native-tools.sh"
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
cp backends/native_mono_test/cases/bench.stag.in "$d/main.stag"
stag_tool "$STAG2_BUILD" compile --target=js -o "$d/gen.mjs" native_mono_gen
stag_tool "$STAG2" compile --target=js -o "$d/bench.mjs" "$d/main.stag"
bootstrap/node "$d/gen.mjs" "$d/main.stag" "$d/plain.ll" "$d/opt.ll"
for level in 0 2; do
  stag_tool "$STAG2" compile --target=native "-O$level" -o "$d/old$level" "$d/main.stag"
  ir=opt
  if [[ $level = 0 ]]; then ir=plain; fi
  "$STAG2_CLANG" -Wno-override-module "-O$level" "$d/$ir.ll" "$STAG2_RUNTIME_A" -pthread -lm -o "$d/new$level"
done
python3 backends/native_mono_test/bench.py "$d"
