#!/usr/bin/env bash
# Run from the worktree after building the native compiler and project driver.
set -euo pipefail
unset CDPATH
root=$(cd "$(dirname "$0")/.." && pwd -P)
case ${STAG_CACHE_DIR:-} in ""|/*) ;; *) export STAG_CACHE_DIR=$PWD/$STAG_CACHE_DIR ;; esac
case ${STAG2_JIT:-} in /*) ;; */*) export STAG2_JIT=$PWD/$STAG2_JIT ;; esac
case ${STAG2_RUNTIME_A:-} in ""|/*) ;; *) export STAG2_RUNTIME_A=$PWD/$STAG2_RUNTIME_A ;; esac
case ${STAG2_RUNTIME_BC:-} in ""|/*) ;; *) export STAG2_RUNTIME_BC=$PWD/$STAG2_RUNTIME_BC ;; esac
case ${STAG2_CLANG:-} in /*) ;; */*) export STAG2_CLANG=$PWD/$STAG2_CLANG ;; esac
case ${STAG2_LD:-} in ''|/*) ;; */*) export STAG2_LD=$PWD/$STAG2_LD ;; esac
cd "$root"
export STAG2_LIBDIR=$root
export STAG2_JIT=${STAG2_JIT:-"$root/_build/stag-jit"}
export STAG2_RUNTIME_A=${STAG2_RUNTIME_A:-"$root/_build/libstag_rt.a"}
export STAG2_RUNTIME_BC=${STAG2_RUNTIME_BC:-"$root/_build/stag_rt.bc"}
export STAG2_CLANG=${STAG2_CLANG:-$(command -v clang)}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$STAG2_CLANG" -Wall -Wextra -Werror -Wpedantic -Ibackends/native/include \
  cli/host/posix/{test_host,sha256}.c backends/native/jit/host.c -pthread -o "$work/test-host"
"$work/test-host"
"${STAG2_NODE:-node}" cli/host/node/test.mjs
compiler=$root/_build/stag2
builder=$root/_build/stag2_build
"$builder" compile --target=native -O0 -o "$work/process-batch" process_batch_test
"$work/process-batch" "${STAG2_NODE:-$(command -v node)}"
mkdir "$work/app" "$work/checks"
touch "$work/stag-project"
echo '(executable (name demo))' > "$work/app/stag"
echo 'let _ = print_int 42' > "$work/app/main.stag"
echo '(test (name checks))' > "$work/checks/stag"
echo 'let%expect_test "answer" = print_int 42; [%expect {| 42 |}]' > "$work/checks/main.stag"
(
  cd "$work"
  export PATH=/no-system-tools
  unset STAG2_NODE
  "$compiler" parse app/main.stag
  "$compiler" check app/main.stag
  test "$("$compiler" run app/main.stag)" = 42
  test "$("$compiler" run --jit app/main.stag)" = 42
  for target in js llvm native; do
    "$compiler" compile --target="$target" -o "standalone-$target" app/main.stag
    test -s "standalone-$target"
  done
  test "$(./standalone-native)" = 42
  "$builder" build
  for target in js browser llvm native; do
    "$builder" compile --target="$target" -o "project-$target" demo
    test -s "project-$target"
  done
  test "$(./project-native)" = 42
  test "$("$builder" exec demo)" = 42
  test "$("$builder" exec --jit demo)" = 42
  "$builder" test checks
  "$builder" test --jit checks
)
(cd "$work" && "$builder" test --js checks)
bash bootstrap/test-ffi.sh env PATH=/no-system-tools "$builder"
echo 'Native host and Node-free CLI checks passed'
