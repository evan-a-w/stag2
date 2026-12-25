#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/../.."
ulimit -c 0
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
driver=(bootstrap/node _build/stag2_build.mjs)
"${driver[@]}" compile --target=js -o "$work/gen.mjs" native_llvm_gen
bootstrap/node "$work/gen.mjs" "$work/plain.ll" "$work/optimised.ll"
runtime=backends/native/runtime
runs=0
for opt in -O0 -O2; do
  flags=(-std=c11 "$opt" -fPIC -Ibackends/native/include -I"$runtime")
  if [[ $opt = -O0 ]]; then flags+=(-Wp,-U_FORTIFY_SOURCE); fi
  inputs=()
  for src in "$runtime"/stag_{heap,stack,gc,exn}.c backends/native_llvm_test/fixture.c; do
    base="$work/$(basename "$src")"
    clang "${flags[@]}" -c "$src" -o "$base.o"
    clang "${flags[@]}" -emit-llvm -c "$src" -o "$base.bc"
    inputs+=(--bitcode "$base.bc")
  done
  ar rcs "$work/rt.a" "$work"/*.o
  for ir in "$work"/{plain,optimised}.ll; do
    clang -Wno-unused-command-line-argument -Wno-override-module "$opt" "$ir" "$work/rt.a" -o "$work/probe"
    for debug in 0 1; do
      echo "$opt $(basename "$ir") STAG_GC_DEBUG=$debug AOT + ORC"
      STAG_GC_DEBUG=$debug "$work/probe"
      STAG_GC_DEBUG=$debug _build/stag-jit --exec "$opt" "${inputs[@]}" "$ir"
      ((runs += 2))
    done
  done
done
test "$runs" -eq 16
echo "Native LLVM AOT and ORC checks passed ($runs runs)"
