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
