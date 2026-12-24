#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/../.."
ulimit -c 0
exec </dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
bootstrap/node _build/stag2_build.mjs compile --target=js -o "$work/gen.mjs" native_mono_gen
runtime=backends/native/runtime
sources=()
for input in backends/native_mono_test/cases/*.stag.in; do
  name=$(basename "$input" .stag.in)
  echo "Generating $name"
  cp "$input" "$work/main.stag"
  bootstrap/node _build/stag2.mjs compile --target=js -o "$work/$name.mjs" "$work/main.stag"
  bootstrap/node "$work/$name.mjs" "$work/file" payload > "$work/$name.expected"
  bootstrap/node _build/stag2.mjs run "$work/main.stag" -- "$work/file" payload > "$work/interpreted"
  cmp "$work/$name.expected" "$work/interpreted"
  sources+=("$input" "$work/$name.plain.ll" "$work/$name.optimised.ll")
done
bootstrap/node "$work/gen.mjs" --cycle "$work/cycle.ir" "$work/mutual.ir" "${sources[@]}"
runs=0
for opt in -O0 -O2; do
  flags=(-std=c11 "$opt" -fPIC -Ibackends/native/include -I"$runtime" -pthread)
  if [[ $opt = -O0 ]]; then flags+=(-Wp,-U_FORTIFY_SOURCE); fi
  inputs=()
  for src in "$runtime"/stag_{heap,stack,gc,exn,prim}.c backends/native/jit/host.c; do
    base="$work/$(basename "$src")"
    clang "${flags[@]}" -c "$src" -o "$base.o"
    # stag-jit already exports the POSIX host functions into the case dylib.
    if [[ $src = backends/native/jit/host.c ]]; then continue; fi
    clang "${flags[@]}" -emit-llvm -c "$src" -o "$base.bc"
    inputs+=(--bitcode "$base.bc")
  done
  ar rcs "$work/rt.a" "$work"/*.o
  for cycle in "$work"/*.ir; do
    clang -Wno-unused-command-line-argument -Wno-override-module "$opt" -x ir "$cycle" -x none "$work/rt.a" -pthread -o "$work/cycle"
    status=0
    STAG_GC_DEBUG=1 "$work/cycle" 2>"$work/err" || status=$?
    test "$status" = 1
    grep -Fxq 'Uncaught exception Invalid_argument: Cyclic global initialization' "$work/err"
  done
  for ir in "$work"/*.ll; do
    file=$(basename "$ir")
    echo "$opt $file"
    clang -Wno-unused-command-line-argument -Wno-override-module "$opt" "$ir" "$work/rt.a" -pthread -o "$work/probe"
    for debug in 0 1; do
      export STAG_GC_DEBUG=$debug
      "$work/probe" "$work/file" payload > "$work/aot"
      cmp "$work/${file%%.*}.expected" "$work/aot"
      _build/stag-jit --exec "$opt" "${inputs[@]}" "$ir" "$work/file" payload > "$work/orc"
      cmp "$work/${file%%.*}.expected" "$work/orc"
      ((runs += 2))
    done
  done
done
echo "Native mono differential checks passed ($runs runs)"
