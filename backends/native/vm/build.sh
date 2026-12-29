#!/usr/bin/env bash
# Build libstag_vm.a (pure C11 Tier-0 VM, zero LLVM dependency).
set -euo pipefail
unset CDPATH
out=${1:-_build}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd)
tmp=$(mktemp -d "$out/.vm.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd -- "$(dirname -- "$0")/.."

cc=${STAG_CC:-${CC:-clang}}
ar=${STAG_AR:-${AR:-ar}}
cflags=(-std=c11 -Wall -Wextra -Werror -O2 -Iinclude -Iruntime -Ivm)
aflags=(-Wall -Wextra -Werror)
case "${STAG_TARGET:-}" in
  *windows*|*mingw*)
    cflags+=(--target="$STAG_TARGET")
    aflags+=(--target="$STAG_TARGET")
    ;;
  "")
    case "$(uname -s)" in
      MSYS*|MINGW*|CYGWIN*) ;;
      *)
        cflags+=(-fPIC)
        aflags+=(-fPIC)
        ;;
    esac
    ;;
  *)
    cflags+=(--target="$STAG_TARGET" -fPIC)
    aflags+=(--target="$STAG_TARGET" -fPIC)
    ;;
esac
"$cc" "${cflags[@]}" -c vm/stag_vm.c -o "$tmp/stag_vm.o"
"$cc" "${aflags[@]}" -c vm/stag_vm_abi.S -o "$tmp/stag_vm_abi.o"
"$ar" rcs "$tmp/libstag_vm.a" "$tmp/stag_vm.o" "$tmp/stag_vm_abi.o"
mv "$tmp/libstag_vm.a" "$out/"
