#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/../../bootstrap/native-tools.sh"
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
t=backends/native_mono_test
make native-assets
runtime=(--runtime-bitcode "$STAG2_RUNTIME_BC")
bash "$t/test-worker.sh"
stag_tool "$STAG2_BUILD" compile --target=js -o "$d/gen.mjs" native_mono_gen
generate() { bootstrap/node "$d/gen.mjs" "$@"; }
generate "$t/ffi.stag.in" "$d/plain.ll" "$d/optimised.ll"
for name in suite setup; do generate --suite "$t/$name.stag.in" "$d/$name.ll"; done
fixtures=(cell redirect delayed code resume wrappers sealed-roundtrip)
for fixture in "${fixtures[@]}"; do generate "--$fixture" "$d/$fixture.ll"; done
generate --bench "$t/bench.stag.in" "$d/bench.ll"
"$STAG2_CLANG" -std=c11 -O2 -fPIC -Ibackends/native/include -emit-llvm -c "$t/ffi.c" -o "$d/ffi.bc"
printf '42Bthirdsecond\n42424242424242424210653532164607182418800017408' > "$d/expected"
printf 'setup=init\nhit=abc\ncompleted=\nfailed=partial\ndiagnostic=Uncaught exception Division_by_zero\nhit=ok\ncompleted=\n1\n' > "$d/suite.expected"
printf 'failed=before\ndiagnostic=Uncaught exception Division_by_zero\n1\n' > "$d/setup.expected"
for opt in -O0 -O2; do
    for fixture in "${fixtures[@]}"; do
        STAG_GC_DEBUG=1 "$STAG2_JIT" --exec "$opt" "${runtime[@]}" "$d/$fixture.ll" > "$d/result"
        test "$(cat "$d/result")" = 42
    done
    for file in plain optimised; do
        "$STAG2_CLANG" -Wno-unused-command-line-argument -Wno-override-module "$opt" -pthread "$d/$file.ll" "$d/ffi.bc" "$STAG2_RUNTIME_A" -lm -o "$d/app"
        for debug in 0 1; do
            STAG_GC_DEBUG=$debug "$d/app" > "$d/result"
            cmp "$d/expected" "$d/result"
            STAG_GC_DEBUG=$debug "$STAG2_JIT" --exec "$opt" "${runtime[@]}" --bitcode "$d/ffi.bc" "$d/$file.ll" > "$d/result"
            cmp "$d/expected" "$d/result"
        done
    done
    # Both setup failure and test failure must allow a subsequent suite.
    for debug in 0 1; do
        first=setup second=suite
        if [[ $debug == 1 ]]; then first=suite second=setup; fi
        STAG_GC_DEBUG=$debug "$STAG2_JIT" "$opt" --offsets --events "$d/log" \
            "${runtime[@]}" "$d/$first.ll" "$d/$second.ll" > "$d/data"
        generate --replay "$d/log" "$d/data" "$t/$first.stag.in" "$t/$second.stag.in" > "$d/replay"
        cat "$d/$first.expected" "$d/$second.expected" > "$d/batch.expected"
        diff -u "$d/batch.expected" "$d/replay"
    done
done
"$STAG2_JIT" --exec -O2 "${runtime[@]}" "$d/bench.ll" > "$d/bench"
cat "$d/bench"
test "$(wc -l < "$d/bench")" = 4
grep -qx init "$d/bench"
for label in addition/1 addition/2 single; do
    grep -Eq "^$label [0-9]+ ns/op \\(5 x [1-9][0-9]*\\)$" "$d/bench"
done
echo "Native FFI, suite replay and benchmark checks passed"
