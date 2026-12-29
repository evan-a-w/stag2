#!/usr/bin/env bash
# Archive and bitcode share runtime-owned I/O, including nested output sinks.
set -euo pipefail
unset CDPATH
out=${1:-_build}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd)
tmp=$(mktemp -d "$out/.runtime.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd -- "$(dirname -- "$0")/.."

flags=(-DSTAG_HOST_WITH_RT -std=c11 -O2 -fPIC -Iinclude -Iruntime)
objects=()
modules=()
for source in runtime/stag_{heap,stack,gc,exn,prim,rt_symbols}.c jit/host.c; do
    name=${source##*/}
    object="$tmp/${name%.c}.o"
    module="$tmp/${name%.c}.bc"
    clang "${flags[@]}" -c "$source" -o "$object"
    clang "${flags[@]}" -emit-llvm -c "$source" -o "$module"
    objects+=("$object")
    modules+=("$module")
done
# Checkpoint harness is AOT-only; ORC JIT supplies its own stag2_checkpoint symbol.
clang "${flags[@]}" -c runtime/stag_checkpoint.c -o "$tmp/stag_checkpoint.o"
objects+=("$tmp/stag_checkpoint.o")
llvm-ar rcsD "$tmp/libstag_rt.a" "${objects[@]}"
llvm-link "${modules[@]}" -o "$tmp/stag_rt.bc"
mv "$tmp/libstag_rt.a" "$tmp/stag_rt.bc" "$out/"
