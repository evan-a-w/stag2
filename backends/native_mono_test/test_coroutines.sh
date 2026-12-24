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
for input in backends/js_test/stag2/local_exceptions.stag.in \
             backends/native_mono_test/cases/{coro_*,exn_*}.stag.in \
             backends/native_mono_test/cases/uncaught/*.stag.in; do
  name=$(basename "$input" .stag.in)
  echo "Generating $name"
  cp "$input" "$work/main.stag"
  bootstrap/node _build/stag2.mjs compile --target=js -o "$work/$name.mjs" "$work/main.stag"
  expected=0
  if [[ $input = */uncaught/* ]]; then expected=1; fi
  echo "$expected" > "$work/$name.status"
  status=0
  bootstrap/node --input-type=module -e '
    try { await import(process.argv[1]) }
    catch (err) {
      if (!err.value) throw err
      console.error(err.message)
      process.exitCode = 1
    }' "$work/$name.mjs" > "$work/$name.out" 2>"$work/$name.err" || status=$?
  test "$status" = "$expected"
  status=0
  bootstrap/node _build/stag2.mjs run "$work/main.stag" > "$work/ref.out" 2>"$work/ref.err" || status=$?
  test "$status" = "$expected"
  cmp "$work/$name.out" "$work/ref.out"
  cmp "$work/$name.err" "$work/ref.err"
  sources+=("$input" "$work/$name.plain.ll" "$work/$name.opt.ll")
done
bootstrap/node "$work/gen.mjs" "${sources[@]}"
runs=0
check_output() {
  local status=0
  "$@" >"$work/actual.out" 2>"$work/actual.err" || status=$?
  test "$status" = "$(<"$work/$name.status")"
  cmp "$work/$name.out" "$work/actual.out"
  cmp "$work/$name.err" "$work/actual.err"
  ((runs += 1))
}
for opt in -O0 -O2; do
  flags=(-std=c11 "$opt" -fPIC -Ibackends/native/include -I"$runtime" -pthread)
  if [[ $opt = -O0 ]]; then flags+=(-Wp,-U_FORTIFY_SOURCE); fi
  inputs=()
  for src in "$runtime"/stag_{heap,stack,gc,exn,prim}.c backends/native/jit/host.c; do
    base="$work/$(basename "$src")"
    clang "${flags[@]}" -c "$src" -o "$base.o"
    if [[ $src = backends/native/jit/host.c ]]; then continue; fi
    clang "${flags[@]}" -emit-llvm -c "$src" -o "$base.bc"
    inputs+=(--bitcode "$base.bc")
  done
  ar rcs "$work/rt.a" "$work"/*.o
  for ir in "$work"/*.ll; do
    file=$(basename "$ir")
    name=${file%%.*}
    echo "$opt $file"
    clang -Wno-unused-command-line-argument -Wno-override-module "$opt" "$ir" "$work/rt.a" -pthread -o "$work/probe"
    for debug in 0 1; do
      export STAG_GC_DEBUG=$debug
      check_output "$work/probe"
      check_output _build/stag-jit --exec "$opt" "${inputs[@]}" "$ir"
    done
  done
done
echo "Coroutine and exception differential checks passed ($runs runs)"
