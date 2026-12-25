#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/../../bootstrap/native-tools.sh"
ulimit -c 0
exec </dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
stag_tool "$STAG2_BUILD" compile --target=js -o "$work/gen.mjs" native_mono_gen
sources=()
for input in backends/js_test/stag2/local_exceptions.stag.in \
             backends/native_mono_test/cases/{coro_*,exn_*}.stag.in \
             backends/native_mono_test/cases/uncaught/*.stag.in; do
  name=$(basename "$input" .stag.in)
  echo "Generating $name"
  cp "$input" "$work/main.stag"
  stag_tool "$STAG2" compile --target=js -o "$work/$name.mjs" "$work/main.stag"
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
  stag_tool "$STAG2" run "$work/main.stag" > "$work/ref.out" 2>"$work/ref.err" || status=$?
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
  for ir in "$work"/*.ll; do
    file=$(basename "$ir")
    name=${file%%.*}
    echo "$opt $file"
    "$STAG2_CLANG" -Wno-unused-command-line-argument -Wno-override-module "$opt" "$ir" "$STAG2_RUNTIME_A" -pthread -lm -o "$work/probe"
    for debug in 0 1; do
      export STAG_GC_DEBUG=$debug
      check_output "$work/probe"
      check_output "$STAG2_JIT" --exec "$opt" --runtime-bitcode "$STAG2_RUNTIME_BC" "$ir"
    done
  done
done
echo "Coroutine and exception differential checks passed ($runs runs)"
