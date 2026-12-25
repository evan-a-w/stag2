# Source before changing directories so relative overrides use the caller's cwd.
unset CDPATH
for var in STAG2_BUILD STAG2 STAG2_JIT STAG2_CLANG STAG2_LIBDIR STAG2_RUNTIME_A STAG2_RUNTIME_BC; do
  path=${!var:-}
  case $path in
    ""|/*) continue ;;
    */*|*.mjs) ;;
    *) case $var in STAG2|STAG2_BUILD|STAG2_JIT|STAG2_CLANG) continue ;; esac ;;
  esac
  printf -v "$var" '%s/%s' "$PWD" "${path#./}"
done
unset var path
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export STAG2_LIBDIR=${STAG2_LIBDIR:-"$PWD"}
export STAG2_CLANG=${STAG2_CLANG:-clang}
export STAG2_JIT=${STAG2_JIT:-"$PWD/_build/stag-jit"}
export STAG2_RUNTIME_A=${STAG2_RUNTIME_A:-"$PWD/_build/libstag_rt.a"}
export STAG2_RUNTIME_BC=${STAG2_RUNTIME_BC:-"$PWD/_build/stag_rt.bc"}

STAG2_BUILD=${STAG2_BUILD:-_build/stag2_build.mjs}
STAG2=${STAG2:-_build/stag2.mjs}
stag_tool() {
  case $1 in
    *.mjs) bootstrap/node "$@" ;;
    *) "$@" ;;
  esac
}
