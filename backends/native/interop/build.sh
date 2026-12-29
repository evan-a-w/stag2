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

cc=${STAG_CC:-${CC:-clang}}
ar=${STAG_AR:-${AR:-ar}}
flags=(-std=c11 -Wall -Wextra -Werror -O2 -Iinclude -Iruntime -Ivm -Ijit -Iinterop)
case "${STAG_TARGET:-}" in
  *windows*|*mingw*)
    flags+=(--target="$STAG_TARGET")
    ;;
  "")
    case "$(uname -s)" in
      MSYS*|MINGW*|CYGWIN*) ;;
      *) flags+=(-fPIC -pthread) ;;
    esac
    ;;
  *)
    flags+=(--target="$STAG_TARGET" -fPIC -pthread)
    ;;
esac
"$cc" "${flags[@]}" -c interop/stag_interop.c -o "$tmp/stag_interop.o"
"$cc" "${flags[@]}" -c interop/stag_bg_jit.c -o "$tmp/stag_bg_jit.o"
"$cc" "${flags[@]}" -c interop/stag_live.c -o "$tmp/stag_live.o"
"$ar" rcs "$tmp/libstag_interop.a" "$tmp/stag_interop.o" "$tmp/stag_bg_jit.o" "$tmp/stag_live.o"
mv "$tmp/libstag_interop.a" "$out/"
