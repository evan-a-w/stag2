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
bootstrap/node "$work/gen.mjs" "$work"
runtime=backends/native/runtime
runs=0
for opt in -O0 -O2 -O3; do
  flags=(-std=c11 "$opt" -fPIC -Ibackends/native/include -I"$runtime")
  if [[ $opt = -O0 ]]; then flags+=(-Wp,-U_FORTIFY_SOURCE); fi
  rt_bcs=()
  for src in "$runtime"/stag_{heap,stack,gc,exn}.c; do
    base="$work/$(basename "$src")"
    clang "${flags[@]}" -c "$src" -o "$base.o"
    clang "${flags[@]}" -emit-llvm -c "$src" -o "$base.bc"
    rt_bcs+=("$base.bc")
  done
  llvm-link "${rt_bcs[@]}" -o "$work/rt.bc"
  clang "${flags[@]}" -c backends/native_llvm_test/fixture.c -o "$work/fixture.c.o"
  clang "${flags[@]}" -emit-llvm -c backends/native_llvm_test/fixture.c -o "$work/fixture.c.bc"
  inputs=(--runtime-bitcode "$work/rt.bc" --bitcode "$work/fixture.c.bc")
  ar rcs "$work/rt.a" "$work"/*.o
  clang -Wno-unused-command-line-argument -Wno-override-module "$opt" "$work"/unit-*.ll "$work/rt.a" -o "$work/split"
  STAG_GC_DEBUG=1 "$work/split"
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
# Verify post-O3 AArch64 Darwin codegen has no callee-pop sub sp after bl and
# no tailcc definition exceeds 8 GPRs or 8 FPRs (LLVM #247777), both standalone
# and after linking C bitcode via --link-bitcode.
cat > "$work/probe_arm64.ll" <<'EOF'
target datalayout = "e-m:o-i64:64-i128:128-n32:64-S128-Fn32"
target triple = "arm64-apple-macos"
define i64 @probe_add(i64 %a, i64 %b) #0 {
  %m = mul i64 %a, 3
  %s = add i64 %m, %b
  %r = add i64 %s, 1
  ret i64 %r
}
attributes #0 = { nounwind "target-cpu"="apple-m1" }
EOF
llvm-as "$work/probe_arm64.ll" -o "$work/probe_arm64.bc"
for ir in "$work"/{plain,optimised}.ll "$work"/unit-*.ll; do
  _build/stag-jit --link-bitcode "$work/linked.bc" "$ir" "$work/probe_arm64.bc"
  for candidate in "$ir" "$work/linked.bc"; do
    opt -mtriple=arm64-apple-macos -passes="default<O3>" -S "$candidate" -o "$work/o3.ll"
    if grep -E '^define .*tailcc ' "$work/o3.ll" | awk -F'[()]' '{
        n = split($2, a, ","); g = 0; f = 0;
        for (i = 1; i <= n; i++) {
          if (a[i] ~ /float|double/) f++; else if (a[i] ~ /[^[:space:]]/) g++;
        }
        if (g > 8 || f > 8) exit 1
      }'; then :; else
      echo "Post-O3 tailcc signature exceeded AArch64 register cap in $candidate" >&2
      exit 1
    fi
    llc -mtriple=arm64-apple-macos -O3 "$work/o3.ll" -o "$work/o3.s"
    if awk '/^\tbl\t/{prev=1; next} prev && /^\tsub\tsp, sp,/{exit 1} {prev=0}' "$work/o3.s"; then :; else
      echo "Found post-bl callee-pop sub sp in AArch64 -O3 assembly for $candidate" >&2
      exit 1
    fi
  done
done
test "$runs" -eq 24
echo "Native LLVM AOT and ORC checks passed ($runs runs)"
