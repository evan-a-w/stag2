#!/usr/bin/env bash
# Build shared libstag_orc.{so,dylib} with zero direct dependency on libstag_rt.a
# (single-instance stag_rt_t rule: host executable supplies runtime/host symbols
# via stag_orc_create_with_symbols).
set -euo pipefail
unset CDPATH
dir=$(cd -- "$(dirname -- "$0")" && pwd)
out=${1:?expected output shared library path}
mkdir -p -- "$(dirname -- "$out")"

cxx=${CXX:-clang++}
libdir=$(llvm-config --libdir)
cxxflags=($(llvm-config --cxxflags))
linkflags=($(llvm-config --ldflags --libs orcjit native irreader passes --system-libs))

case "$(uname -s)" in
  Darwin)
    shared_flags=(-dynamiclib -install_name "@rpath/$(basename -- "$out")" -Wl,-rpath,"$libdir")
    pic_flags=(-fPIC)
    ;;
  MSYS*|MINGW*|CYGWIN*)
    shared_flags=(-shared)
    pic_flags=()
    ;;
  *)
    shared_flags=(-shared -Wl,-z,defs -Wl,-rpath,"$libdir")
    pic_flags=(-fPIC)
    ;;
esac

tmp="$out.tmp.$$"
trap 'rm -f "$tmp"' EXIT
"$cxx" "${cxxflags[@]}" -std=c++17 -O2 -fno-exceptions "${pic_flags[@]}" \
  -DSTAG_ORC_EXPORTS -DSTAG_ORC_NO_DEFAULT_CREATE \
  -I"$dir/../runtime" -I"$dir/../include" \
  "$dir/stag_orc.cpp" -o "$tmp" \
  "${shared_flags[@]}" "${linkflags[@]}"
mv -f "$tmp" "$out"
