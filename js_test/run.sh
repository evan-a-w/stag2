#!/usr/bin/env bash
set -euo pipefail

compiler=$1
mkdir "$2"
cd "$2"

node --input-type=module <<'JS'
import {writeFileSync} from 'node:fs';
const bytes = Buffer.from(Array.from({length: 256}, (_, i) => i));
const literal = Array.from(bytes, b => '\\x' + b.toString(16).padStart(2, '0')).join('');
writeFileSync('bytes.stag', 'let _ = print_endline "' + literal + '"\n');
writeFileSync('bytes.expected', Buffer.concat([bytes, Buffer.from('\n')]));
const tuple = f => '(' + Array.from({length: 25}, (_, i) => f(i)).join(', ') + ')';
const pattern = tuple(() => '(0 | 1)');
const yes = tuple(i => i % 2);
const no = tuple(i => i === 24 ? 2 : 1);
writeFileSync('wide.stag', [
  'let choose t = match t with ' + pattern + ' -> 42 | _ -> 0',
  'let _ = print_endline (Int.to_string (choose ' + yes + '))',
  'let _ = print_endline (Int.to_string (choose ' + no + '))',
  ''
].join('\n'));
writeFileSync('wide.expected', '42\n0\n');
JS

cat > recursion.stag <<'STAG'
let countdown n =
  match Int.equal n 0 with
  | true -> 0
  | false -> countdown (Int.sub n 1)
let count n =
  match Int.equal n 0 with
  | true -> 0
  | false -> Int.add 1 (count (Int.sub n 1))
let _ = print_endline (Int.to_string (countdown 20000))
let _ = print_endline (Int.to_string (count 20000))
let _ = print_endline (Int.to_string (Int.add 9223372036854775807 1))
STAG
printf '0\n20000\n-9223372036854775808\n' > recursion.expected

for name in bytes recursion; do
  node "$compiler" compile --target=js -o "$name.mjs" "$name.stag"
  node "$name.mjs" > "$name.actual"
  cmp "$name.expected" "$name.actual"
done

cat > either.stag <<'STAG'
let choose pair =
  match pair with
  | (x, 0) | (0, x) -> x
  | _ -> -1
let _ = print_endline (Int.to_string (choose (11, 0)))
let _ = print_endline (Int.to_string (choose (0, 23)))
let _ = print_endline (Int.to_string (choose (1, 1)))
STAG
printf '11\n23\n-1\n' > either.expected
for name in either wide; do
  node "$compiler" run "$name.stag" > "$name.interpreted"
  cmp "$name.expected" "$name.interpreted"
  node "$compiler" compile --target=js -o "$name.mjs" "$name.stag"
  node "$name.mjs" > "$name.actual"
  cmp "$name.expected" "$name.actual"
done
echo 'JS byte strings, overflow, deep calls and alternative bindings passed'
