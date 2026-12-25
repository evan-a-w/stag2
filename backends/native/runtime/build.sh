#!/usr/bin/env bash
# Run from any directory. The batch worker supplies host I/O itself.
set -euo pipefail
unset CDPATH
out=${1:-_build}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd)
tmp=$(mktemp -d "$out/.runtime.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd -- "$(dirname -- "$0")/.."

flags=(-std=c11 -O2 -fPIC -Iinclude -Iruntime)
objects=()
modules=()
for source in runtime/stag_{heap,stack,gc,exn,prim}.c; do
    name=${source##*/}
    object="$tmp/${name%.c}.o"
    module="$tmp/${name%.c}.bc"
    clang "${flags[@]}" -c "$source" -o "$object"
    clang "${flags[@]}" -emit-llvm -c "$source" -o "$module"
    objects+=("$object")
    modules+=("$module")
done
clang "${flags[@]}" -c runtime/stag_rt_symbols.c -o "$tmp/stag_rt_symbols.o"
clang "${flags[@]}" -c jit/host.c -o "$tmp/host.o"
llvm-ar rcsD "$tmp/libstag_rt.a" "${objects[@]}" "$tmp/stag_rt_symbols.o" "$tmp/host.o"
llvm-link "${modules[@]}" -o "$tmp/stag_rt.bc"
mv "$tmp/libstag_rt.a" "$tmp/stag_rt.bc" "$out/"
