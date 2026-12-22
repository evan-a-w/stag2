#!/usr/bin/env bash
set -euo pipefail

compiler=$1
host=$(cd "$(dirname "$0")/../.." && pwd)/bootstrap/node
worker=$2
if [[ $# -eq 3 ]]; then
  archive=--no-runtime
  dir=$3
else
  archive=${3:---no-runtime}
  dir=$4
fi
fixtures=$(dirname "$0")/../js_test
mkdir "$dir"
for name in append closures direct growth heap; do
  cp "$(dirname "$0")/$name.stag.in" "$dir/$name.stag"
done
for name in modes integers exceptions implicits places offsets scalars variants records arrays; do
  cp "$fixtures/$name.stag.in" "$dir/$name.stag"
done
for name in record_shadow code structure contexts coroutines sealed_frames local_exceptions; do
  cp "$fixtures/stag2/$name.stag.in" "$dir/$name.stag"
done
modules=()
cases=(modes integers exceptions closures direct append implicits growth heap places offsets scalars variants records arrays record_shadow code structure contexts coroutines sealed_frames local_exceptions)
for name in "${cases[@]}"; do
  "$host" "$compiler" run "$dir/$name.stag" > "$dir/$name.expected"
  "$host" "$compiler" compile --target=llvm -o "$dir/$name.ll" "$dir/$name.stag"
  modules+=("$dir/$name.ll")
done
"$host" "$compiler" compile --target=js -o "$dir/direct.mjs" "$dir/direct.stag"
"$host" "$dir/direct.mjs" > "$dir/direct.js.actual"
cmp "$dir/direct.expected" "$dir/direct.js.actual"
"$worker" --offsets "$archive" "${modules[@]}" "${modules[@]}" > "$dir/actual" 2> "$dir/log" || {
  cat "$dir/log" >&2
  exit 1
}
node --input-type=module - "$dir" "${cases[@]}" "${cases[@]}" <<'JS'
import {readFileSync} from 'node:fs';
import assert from 'node:assert/strict';

const [dir, ...cases] = process.argv.slice(2);
const actual = readFileSync(dir + '/actual');
const lines = readFileSync(dir + '/log', 'utf8').trim().split('\n');
assert.equal(lines.length, cases.length);
let offset = 0;
for (const [index, name] of cases.entries()) {
  const record = /^case (\d+) compile_us \d+ run_us \d+ status 0 stdout_end (\d+)$/.exec(lines[index]);
  assert.ok(record, lines[index]);
  assert.equal(Number(record[1]), index);
  const end = Number(record[2]);
  assert.deepEqual(actual.subarray(offset, end), readFileSync(dir + '/' + name + '.expected'), name);
  offset = end;
}
assert.equal(offset, actual.length);
JS

printf 'let main : unit = raise (Failure "stop")\n' > "$dir/uncaught.stag"
"$host" "$compiler" compile --target=llvm -o "$dir/uncaught.ll" "$dir/uncaught.stag"
status=0
"$worker" "$archive" "$dir/uncaught.ll" 2> "$dir/uncaught.log" || status=$?
test "$status" -eq 1
grep -Eq '^case 0 compile_us [0-9]+ run_us [0-9]+ status 1$' "$dir/uncaught.log"

cat > "$dir/tail_calls.stag" <<'STAG'
let even n =
  match Int.equal n 0 with
  | true -> 1
  | false -> odd (Int.sub n 1)
let odd n =
  match Int.equal n 0 with
  | true -> 0
  | false -> even (Int.sub n 1)
let sum_loop n acc =
  match Int.equal n 0 with
  | true -> acc
  | false -> sum_loop (Int.sub n 1) (Int.add acc n)
let main =
  print_endline (Int.to_string (even 1000000));
  print_endline (Int.to_string (odd 1000001));
  print_endline (Int.to_string (even 1000001));
  print_endline (Int.to_string (sum_loop 1000000 0))
STAG
printf '1\n1\n0\n500000500000\n' > "$dir/tail_calls.expected"
"$host" "$compiler" compile --target=llvm -o "$dir/tail_calls.ll" "$dir/tail_calls.stag"
grep -Fq 'musttail call' "$dir/tail_calls.ll"
"$worker" "$archive" "$dir/tail_calls.ll" > "$dir/tail_calls.actual" 2> "$dir/tail_calls.log"
cmp "$dir/tail_calls.expected" "$dir/tail_calls.actual"
grep -Eq '^case 0 compile_us [0-9]+ run_us [0-9]+ status 0$' "$dir/tail_calls.log"
