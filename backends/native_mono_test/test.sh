#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/../../bootstrap/native-tools.sh"
ulimit -c 0
exec </dev/null
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
stag_tool "$STAG2_BUILD" compile --target=js -o "$work/gen.mjs" native_mono_gen
sources=()
for input in backends/native_mono_test/cases/*.stag.in; do
  name=$(basename "$input" .stag.in)
  echo "Generating $name"
  cp "$input" "$work/main.stag"
  stag_tool "$STAG2" compile --target=js -o "$work/$name.mjs" "$work/main.stag"
  bootstrap/node "$work/$name.mjs" "$work/file" payload > "$work/$name.expected"
  stag_tool "$STAG2" run "$work/main.stag" -- "$work/file" payload > "$work/interpreted"
  cmp "$work/$name.expected" "$work/interpreted"
  sources+=("$input" "$work/$name.plain.ll" "$work/$name.optimised.ll")
done
bootstrap/node "$work/gen.mjs" --cycle "$work/cycle.ir" "$work/mutual.ir" "${sources[@]}"
bootstrap/node "$work/gen.mjs" --iface-first-full "$work/iface_first_full.ll"
bootstrap/node "$work/gen.mjs" --iface-first-scc "$work/iface_first_scc.ll"
printf '112\n12abc\n0\n19\n22\n33\n41\ncaught:hello\n88\n42\n55\npoly\n18\n22\n22\n20\n42\n7\n39\n14\n' > "$work/iface_first_full.expected"
printf '27\n118\n' > "$work/iface_first_scc.expected"
runs=0
for opt in -O0 -O2; do
  for cycle in "$work"/*.ir; do
    "$STAG2_CLANG" -Wno-unused-command-line-argument -Wno-override-module "$opt" -x ir "$cycle" -x none "$STAG2_RUNTIME_A" -pthread -lm -o "$work/cycle"
    status=0
    STAG_GC_DEBUG=1 "$work/cycle" 2>"$work/err" || status=$?
    test "$status" = 1
    grep -Fxq 'Cyclic global initialization' "$work/err"
  done
  for ir in "$work"/*.ll; do
    file=$(basename "$ir")
    echo "$opt $file"
    "$STAG2_CLANG" -Wno-unused-command-line-argument -Wno-override-module "$opt" "$ir" "$STAG2_RUNTIME_A" -pthread -lm -o "$work/probe"
    for debug in 0 1; do
      export STAG_GC_DEBUG=$debug
      "$work/probe" "$work/file" payload > "$work/aot"
      cmp "$work/${file%%.*}.expected" "$work/aot"
      "$STAG2_JIT" --exec "$opt" --runtime-bitcode "$STAG2_RUNTIME_BC" "$ir" "$work/file" payload > "$work/orc"
      cmp "$work/${file%%.*}.expected" "$work/orc"
      ((runs += 2))
    done
  done
done
echo "Native mono differential checks passed ($runs runs)"
