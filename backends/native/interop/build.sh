#!/usr/bin/env bash
# Build libstag_interop.a (C11 cross-tier interop: Compiled <-> Tier-0 VM).
set -euo pipefail
unset CDPATH
out=${1:-_build}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd)
tmp=$(mktemp -d "$out/.interop.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd -- "$(dirname -- "$0")/.."

cc=${CC:-clang}
ar=${AR:-ar}
flags=(-std=c11 -Wall -Wextra -Werror -O2 -fPIC -pthread -Iinclude -Iruntime -Ivm -Ijit -Iinterop)
"$cc" "${flags[@]}" -c interop/stag_interop.c -o "$tmp/stag_interop.o"
"$cc" "${flags[@]}" -c interop/stag_bg_jit.c -o "$tmp/stag_bg_jit.o"
"$ar" rcs "$tmp/libstag_interop.a" "$tmp/stag_interop.o" "$tmp/stag_bg_jit.o"
mv "$tmp/libstag_interop.a" "$out/"
