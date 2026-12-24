#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
t=backends/native_mono_test
r=backends/native/runtime
bootstrap/node _build/stag2_build.mjs compile --target=js -o "$d/gen.mjs" native_mono_gen
generate() { bootstrap/node "$d/gen.mjs" "$@"; }
generate "$t/ffi.stag.in" "$d/plain.ll" "$d/optimised.ll"
for name in suite setup; do generate --suite "$t/$name.stag.in" "$d/$name.ll"; done
generate --cell "$d/cell.ll"
generate --redirect "$d/redirect.ll"
generate --delayed "$d/delayed.ll"
generate --bench "$t/bench.stag.in" "$d/bench.ll"
clang -std=c11 -O2 -fPIC -shared -pthread -Ibackends/native/include -I"$r" \
    "$r"/stag_{heap,stack,gc,exn,prim}.c backends/native/jit/host.c "$t/ffi.c" -o "$d/libguest.so"
printf '42Bthirdsecond\n42424242424242424210653532164607182418800017408' > "$d/expected"
printf 'setup=init\nhit=abc\ncompleted=\nfailed=partial\ndiagnostic=Uncaught exception Division_by_zero\nhit=ok\ncompleted=\n1\n' > "$d/suite.expected"
printf 'failed=before\ndiagnostic=Uncaught exception Division_by_zero\n1\n' > "$d/setup.expected"
for opt in -O0 -O2; do
    for fixture in cell redirect delayed; do
        STAG_GC_DEBUG=1 _build/stag-jit --exec "$opt" --library "$d/libguest.so" "$d/$fixture.ll" > "$d/result"
        test "$(cat "$d/result")" = 42
    done
    for file in plain optimised; do
        clang -Wno-unused-command-line-argument -Wno-override-module "$opt" "$d/$file.ll" "$d/libguest.so" -o "$d/app"
        for debug in 0 1; do
            STAG_GC_DEBUG=$debug "$d/app" > "$d/result"
            cmp "$d/expected" "$d/result"
            STAG_GC_DEBUG=$debug _build/stag-jit --exec "$opt" --library "$d/libguest.so" "$d/$file.ll" > "$d/result"
            cmp "$d/expected" "$d/result"
        done
    done
    for name in suite setup; do
        STAG_GC_DEBUG=1 _build/stag-jit "$opt" --library "$d/libguest.so" --offsets --events "$d/log" --no-runtime "$d/$name.ll" > "$d/data"
        generate --replay "$t/$name.stag.in" "$d/log" "$d/data" > "$d/replay"
        diff -u "$d/$name.expected" "$d/replay"
    done
done
_build/stag-jit --exec -O2 --library "$d/libguest.so" "$d/bench.ll" > "$d/bench"
cat "$d/bench"
test "$(wc -l < "$d/bench")" = 4
grep -qx init "$d/bench"
for label in addition/1 addition/2 single; do
    grep -Eq "^$label [0-9]+ ns/op \\(5 x [1-9][0-9]*\\)$" "$d/bench"
done
echo "Native FFI, suite replay and benchmark checks passed"
