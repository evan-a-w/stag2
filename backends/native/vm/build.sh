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

cc=${CC:-clang}
ar=${AR:-ar}
flags=(-std=c11 -Wall -Wextra -Werror -O2 -fPIC -Iinclude -Iruntime -Ivm)
"$cc" "${flags[@]}" -c vm/stag_vm.c -o "$tmp/stag_vm.o"
"$cc" -Wall -Wextra -Werror -fPIC -c vm/stag_vm_abi.S -o "$tmp/stag_vm_abi.o"
"$ar" rcs "$tmp/libstag_vm.a" "$tmp/stag_vm.o" "$tmp/stag_vm_abi.o"
mv "$tmp/libstag_vm.a" "$out/"
