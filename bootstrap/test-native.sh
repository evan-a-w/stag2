#!/usr/bin/env bash
# Exercise the installed commands without a developer shell or host toolchain.
set -euo pipefail
bin=$(cd "$1" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
unset STAG2_JIT STAG2_CLANG STAG2_RUNTIME
touch stag-project
printf '(executable (name stag))\n' > stag
cp stag original
mkdir -p nested/child
ln -s nested/child link
printf 'let _ = print_int (Int.add 40 2)\n' > main.stag
printf '42' > expected
(
  export PATH=/no-system-tools
  "$bin/stag" run --jit main.stag > file-jit 2> diagnostics
  "$bin/stag" compile --target=native -o 'link/../file output' main.stag
  './nested/file output' > file-aot
  "$bin/stag-build" exec --jit stag > project-jit
  "$bin/stag-build" compile --target=llvm -o demo.ll stag
  "$bin/stag-build" compile --target=native stag
  ./_build/stag > project-aot
)
test ! -s diagnostics
cmp original stag
for output in file-jit file-aot project-jit project-aot; do
  cmp expected "$output"
done
