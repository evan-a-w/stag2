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

CC=${STAG_CC:-clang}
AR=${STAG_AR:-llvm-ar}
LINK=${STAG_LLVM_LINK:-llvm-link}
flags=(-DSTAG_HOST_WITH_RT -std=c11 -O2 -Iinclude -Iruntime)
case "${STAG_TARGET:-}" in
  *windows*|*mingw*)
    flags+=(--target="$STAG_TARGET")
    ;;
  "")
    case "$(uname -s)" in
      MSYS*|MINGW*|CYGWIN*) ;;
      *) flags+=(-fPIC) ;;
    esac
    ;;
  *)
    flags+=(--target="$STAG_TARGET" -fPIC)
    ;;
esac
objects=()
modules=()
for source in runtime/stag_{heap,stack,gc,exn,prim,rt_symbols}.c jit/host.c; do
    name=${source##*/}
    object="$tmp/${name%.c}.o"
    module="$tmp/${name%.c}.bc"
    "$CC" "${flags[@]}" -c "$source" -o "$object"
    "$CC" "${flags[@]}" -emit-llvm -c "$source" -o "$module"
    objects+=("$object")
    modules+=("$module")
done
# Checkpoint harness is AOT-only; ORC JIT supplies its own stag2_checkpoint symbol.
"$CC" "${flags[@]}" -c runtime/stag_checkpoint.c -o "$tmp/stag_checkpoint.o"
objects+=("$tmp/stag_checkpoint.o")
"$AR" rcsD "$tmp/libstag_rt.a" "${objects[@]}"
"$LINK" "${modules[@]}" -o "$tmp/stag_rt.bc"
mv "$tmp/libstag_rt.a" "$tmp/stag_rt.bc" "$out/"
