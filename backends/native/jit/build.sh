#!/usr/bin/env bash
set -eu
# llvm-config supplies the C++ ABI flags for the installed LLVM.
"${CXX:-clang++}" $(llvm-config --cxxflags) -std=c++17 -O2 \
  "$(dirname "$0")/worker.cpp" -o "${1:?expected output executable path}" \
  $(llvm-config --ldflags --libs orcjit native irreader --system-libs)
