#!/usr/bin/env bash
set -eu
dir=$(dirname "$0")
obj=$(mktemp)
trap 'rm -f "$obj"' EXIT
"${CC:-clang}" -O2 -pthread -c "$dir/host.c" -o "$obj"
# llvm-config supplies the C++ ABI flags for the installed LLVM.
"${CXX:-clang++}" $(llvm-config --cxxflags) -std=c++17 -O2 \
  -pthread "$dir/worker.cpp" "$obj" -o "${1:?expected output executable path}" \
  $(llvm-config --ldflags --libs orcjit native irreader passes linker bitwriter --system-libs)
