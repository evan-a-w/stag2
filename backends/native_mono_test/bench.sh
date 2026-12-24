#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/../.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
cp backends/native_mono_test/cases/bench.stag.in "$d/main.stag"
bootstrap/node _build/stag2_build.mjs compile --target=js -o "$d/gen.mjs" native_mono_gen
bootstrap/node _build/stag2.mjs compile --target=js -o "$d/bench.mjs" "$d/main.stag"
bootstrap/node "$d/gen.mjs" "$d/main.stag" "$d/plain.ll" "$d/opt.ll"
for level in 0 2; do
  bootstrap/node _build/stag2.mjs compile --target=native "-O$level" -o "$d/old$level" "$d/main.stag"
  ir=opt
  flags=()
  if [[ $level = 0 ]]; then ir=plain; flags+=(-Wp,-U_FORTIFY_SOURCE); fi
  clang -std=c11 -Wno-unused-command-line-argument -Wno-override-module "-O$level" "${flags[@]}" \
    "$d/$ir.ll" -Ibackends/native/include backends/native/runtime/stag_{heap,stack,gc,exn,prim}.c \
    backends/native/jit/host.c -pthread -o "$d/new$level"
done
python3 backends/native_mono_test/bench.py "$d"
