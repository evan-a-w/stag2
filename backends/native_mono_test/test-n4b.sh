#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
t=backends/native_mono_test
make _build/stag-jit _build/libstag_rt.a _build/stag_rt.bc
runtime=(--runtime-bitcode _build/stag_rt.bc)
bash "$t/test-worker.sh"
bootstrap/node _build/stag2_build.mjs compile --target=js -o "$d/gen.mjs" native_mono_gen
generate() { bootstrap/node "$d/gen.mjs" "$@"; }
generate "$t/ffi.stag.in" "$d/plain.ll" "$d/optimised.ll"
for name in suite setup; do generate --suite "$t/$name.stag.in" "$d/$name.ll"; done
fixtures=(cell redirect delayed code resume wrappers)
for fixture in "${fixtures[@]}"; do generate "--$fixture" "$d/$fixture.ll"; done
generate --bench "$t/bench.stag.in" "$d/bench.ll"
clang -std=c11 -O2 -fPIC -Ibackends/native/include -emit-llvm -c "$t/ffi.c" -o "$d/ffi.bc"
printf '42Bthirdsecond\n42424242424242424210653532164607182418800017408' > "$d/expected"
printf 'setup=init\nhit=abc\ncompleted=\nfailed=partial\ndiagnostic=Uncaught exception Division_by_zero\nhit=ok\ncompleted=\n1\n' > "$d/suite.expected"
printf 'failed=before\ndiagnostic=Uncaught exception Division_by_zero\n1\n' > "$d/setup.expected"
for opt in -O0 -O2; do
    for fixture in "${fixtures[@]}"; do
        STAG_GC_DEBUG=1 _build/stag-jit --exec "$opt" "${runtime[@]}" "$d/$fixture.ll" > "$d/result"
        test "$(cat "$d/result")" = 42
    done
    for file in plain optimised; do
        clang -Wno-unused-command-line-argument -Wno-override-module "$opt" -pthread "$d/$file.ll" "$d/ffi.bc" _build/libstag_rt.a -o "$d/app"
        for debug in 0 1; do
            STAG_GC_DEBUG=$debug "$d/app" > "$d/result"
            cmp "$d/expected" "$d/result"
            STAG_GC_DEBUG=$debug _build/stag-jit --exec "$opt" "${runtime[@]}" --bitcode "$d/ffi.bc" "$d/$file.ll" > "$d/result"
            cmp "$d/expected" "$d/result"
        done
    done
    # Both setup failure and test failure must allow a subsequent suite.
    for debug in 0 1; do
        first=setup second=suite
        if [[ $debug == 1 ]]; then first=suite second=setup; fi
        STAG_GC_DEBUG=$debug _build/stag-jit "$opt" --offsets --events "$d/log" \
            "${runtime[@]}" "$d/$first.ll" "$d/$second.ll" > "$d/data"
        generate --replay "$d/log" "$d/data" "$t/$first.stag.in" "$t/$second.stag.in" > "$d/replay"
        cat "$d/$first.expected" "$d/$second.expected" > "$d/batch.expected"
        diff -u "$d/batch.expected" "$d/replay"
    done
done
_build/stag-jit --exec -O2 "${runtime[@]}" "$d/bench.ll" > "$d/bench"
cat "$d/bench"
test "$(wc -l < "$d/bench")" = 4
grep -qx init "$d/bench"
for label in addition/1 addition/2 single; do
    grep -Eq "^$label [0-9]+ ns/op \\(5 x [1-9][0-9]*\\)$" "$d/bench"
done
echo "Native FFI, suite replay and benchmark checks passed"
