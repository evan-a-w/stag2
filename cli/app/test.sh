#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
host=$(cd "$(dirname "$0")/../.." && pwd)/bootstrap/node
mkdir "$2"
cd "$2"

printf 'let show = print_endline\n' > helper.stag
printf 'let _ = Core.List.iter Helper.show (argv ())\n' > main.stag
sources=(main.stag helper.stag)
"$host" "$compiler" run "${sources[@]}" > actual
test ! -s actual
"$host" "$compiler" run "${sources[@]}" -- > actual
test ! -s actual
args=('two words' '' '-flag' '--' 'not-a-file.stag')
printf '%s\n' "${args[@]}" > expected
"$host" "$compiler" run "${sources[@]}" -- "${args[@]}" > actual
cmp expected actual
"$host" "$compiler" compile --target=js -o main.mjs "${sources[@]}"
"$host" main.mjs "${args[@]}" > compiled
cmp expected compiled

status=0
"$host" "$compiler" run -- main.stag > actual 2>err || status=$?
test "$status" = 2
grep -Fq 'usage: stag2' err
echo 'CLI argument forwarding passed'

cat > foreign.stag <<'STAG'
external identity : int -> int = "identity" [@@js]
let before = print_int 1
let result = identity 42
STAG
reject_foreign() {
  local status=0
  "$host" "$compiler" "$@" foreign.stag >actual 2>err || status=$?
  test "$status" -eq 1
  test ! -s actual
  grep -Fq 'foreign.stag:3:14: unsupported-external:' err
}
reject_foreign run
reject_foreign run --jit
reject_foreign compile --target=llvm -o foreign.ll
reject_foreign compile --target=native -o foreign
echo 'Standalone JS dependency checks passed'
