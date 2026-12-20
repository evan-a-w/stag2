#!/usr/bin/env bash
set -euo pipefail

compiler=$1
host=$(cd "$(dirname "$0")/../.." && pwd)/bootstrap/node
mkdir "$2"
for name in places exceptions modes integers scalars implicits offsets variants records arrays; do
  cp "$(dirname "$0")/$name.stag.in" "$2/$name.stag"
done
for name in record_shadow code structure contexts coroutines sealed_frames local_exceptions; do
  cp "$(dirname "$0")/stag2/$name.stag.in" "$2/$name.stag"
done
cd "$2"
printf '42\n100\n6\n8\n125\n43\n10\n7\n5\n42\n23\n9\n48\n48\n5\n0\n1\n2\n10\nyes\n7\n42\nraised\n' > code.expected
printf '2\n42\n9\n10\n' > structure.expected
printf '84\n45\n45\n44\n5\n9\n84\n5\n' > contexts.expected
cat > coroutines.expected <<'EXPECTED'
Y6Y12R4Y30R31
lifecycle: c=2 f=3
Y7boomdone
exception: c=1 f=2
Y1R2R2 Y10R16R111 Y7R10R37
Y1Y2Y2R66|Y2Y2R12
Y1Y2Y3caught:boomR99|Y2Y3caught:boomR99
Y1Y2R13|Y2R13
Y10Y6R16|Y51R151
2 12 2 1
0 1
3 4
size_ok
Y1R77R77 Y0Y1R2|Y1R2
Y1Y3Y6Y10R15|Y11Y31Y61R101
Y0Y1Y10Y11R10|Y1Y10Y11R100
Y11Y21R44|Y21R332
poly-pair: c=1 f=2
119 164
env-vals: c=1 f=2
9 9 2 5 1 3 sealed_size_ok 42
EXPECTED
printf 'local_sz_ok 10 77 20 5 10\n' > sealed_frames.expected
cat > local_exceptions.expected <<'EXPECTED'
TFFTF
2:b
missing
42 1 0 35
T 115 130 T 8 -1 10 TFFT
EXPECTED
printf '4\n4\n8\nempty\n24\nArray.make\nArray.make\n42\nindex out of bounds\nindex out of bounds\n' > arrays.expected
printf '1500\n42\n0\n12\n' > variants.expected
printf '274\n1234\nhello\n22\n' > records.expected
printf 'hello\n22\n' > record_shadow.expected
printf "4\n9\n4\n15\n4\n31\n12\n71\n55\n" > offsets.expected
printf '8\n8\n11\n21\n31\n41\n5\n42\n51\n52\n' > exceptions.expected
printf '42\n1\n9\n4\n3\n7\n0\n8\n8\n2\n1\n3\n3\n9\n9\n8\n5\n2\n' > places.expected

node --input-type=module <<'JS'
import {writeFileSync} from 'node:fs';
const bytes = Buffer.from(Array.from({length: 256}, (_, i) => i));
const literal = Array.from(bytes, b => '\\x' + b.toString(16).padStart(2, '0')).join('');
writeFileSync('bytes.stag', [
  'let bytes = "' + literal + '"',
  'let loop i = match Int.equal i (String.length bytes) with',
  "  | true -> print_char '\\n'",
  '  | false -> print_char (Char.of_code (Char.code (String.get bytes i))); loop (Int.add i 1)',
  'let _ = loop 0',
].join('\n'));
writeFileSync('bytes.expected', Buffer.concat([bytes, Buffer.from('\n')]));
const tuple = f => '(' + Array.from({length: 25}, (_, i) => f(i)).join(', ') + ')';
const pattern = tuple(() => '(0 | 1)');
const yes = tuple(i => i % 2);
const no = tuple(i => i === 24 ? 2 : 1);
writeFileSync('wide.stag', [
  'let choose t = match t with ' + pattern + ' -> 42 | _ -> 0',
  'let matched = print_endline (Int.to_string (choose ' + yes + '))',
  'let missed = print_endline (Int.to_string (choose ' + no + '))',
  ''
].join('\n'));
writeFileSync('wide.expected', '42\n0\n');
const list = xs => '[' + xs.join('; ') + ']';
for (const [name, size] of [['shortlist', 128], ['longlist', 256]]) {
  const prefix = Array(size).fill('_');
  const values = list([...prefix.map(() => 1), 42]);
  writeFileSync(name + '.stag', [
    'let last xs = match xs with ' + list([...prefix, 'x']) + ' -> x | _ -> -1',
    'let full = print_endline (Int.to_string (last ' + values + '))',
    'let short = print_endline (Int.to_string (last [1; 2]))',
    ''
  ].join('\n'));
  writeFileSync(name + '.expected', '42\n-1\n');
}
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
let tail = print_endline (Int.to_string (countdown 20000))
let deep = print_endline (Int.to_string (count 20000))
let overflow = print_endline (Int.to_string (Int.add 9223372036854775807 1))
STAG
printf '0\n20000\n-9223372036854775808\n' > recursion.expected

for name in bytes recursion; do
  "$host" "$compiler" compile --target=js -o "$name.mjs" "$name.stag"
  node "$name.mjs" > "$name.actual"
  cmp "$name.expected" "$name.actual"
done

cat > either.stag <<'STAG'
let choose pair =
  match pair with
  | (x, 0) | (0, x) -> x
  | _ -> -1
let left = print_endline (Int.to_string (choose (11, 0)))
let right = print_endline (Int.to_string (choose (0, 23)))
let neither = print_endline (Int.to_string (choose (1, 1)))
STAG
printf '11\n23\n-1\n' > either.expected
cat > collections.stag <<'STAG'
let example n =
  let a = [|n|] in
  let read i = a.[i] in
  let boxed = Box.make a in
  let push = Array.push boxed.* in
  push 9;
  match a with
  | [|_|] -> -1
  | [|x; y; ..|] -> Int.add (Int.add x y) (Int.add (Array.length a) (read 1))
  | _ -> 0
let first xs =
  match xs with
  | Nil -> 0
  | Cons *(x, _) -> x
let pair xs =
  match xs with
  | [x; y] -> Int.add x y
  | _ -> 0
let array_result = print_endline (Int.to_string (example 1))
let nonempty = print_endline (Int.to_string (first [5; 3]))
let empty = print_endline (Int.to_string (first []))
let two = print_endline (Int.to_string (pair (Cons (Box.make (7, [4])))))
let three = print_endline (Int.to_string (pair [1; 2; 3]))
STAG
printf '21\n5\n0\n11\n0\n' > collections.expected

printf '42\n' > modes.expected
printf '%b' '-9223372036854775808\n9223372036854775807\n-2\n-9223372036854775808\n-9223372036854775808\n0\n-2\n-1\n-2\n1\n42\n42\n-9223372036854775808\n-1\n-9223372036854775808\n9223372036854775807\n1\n-1\n0\n011000011\n000111100\n101010101\n011001100\n000110011\n0\n' > integers.expected
cat >> integers.expected <<'EXPECTED'
9223372036854775807
1
-9223372036854775808
-1
-9223372036854775808
9223372036854775807
9223372036854775807
-2
-1
EXPECTED
printf '\000\177\200\377\n' > scalars.expected
cat >> scalars.expected <<'EXPECTED'
4
255
1
-1
0
11110
A//C
0
Char.of_code: invalid character code -1
Char.of_code: invalid character code 256
String.get: index 4 out of bounds of a string of length 4
String.get: index -9223372036854775808 out of bounds of a string of length 4
String.sub: invalid substring (position -1, length 1) of a string of length 4
String.sub: invalid substring (position 0, length -1) of a string of length 4
String.sub: invalid substring (position 2, length 9223372036854775807) of a string of length 4
EXPECTED
printf 'explicit 122explicit 12\n42\nexplicit 5\n7\n8\n999\nexplicit 10\ncopied\n17\ncustom 19\n11\n22\n14\n' > implicits.expected
for name in exceptions places modes integers scalars implicits offsets variants records record_shadow arrays code structure contexts coroutines sealed_frames local_exceptions either wide collections shortlist longlist; do
  "$host" "$compiler" run "$name.stag" > "$name.interpreted"
  cmp "$name.expected" "$name.interpreted"
  "$host" "$compiler" compile --target=js -o "$name.mjs" "$name.stag"
  node "$name.mjs" > "$name.actual"
  cmp "$name.expected" "$name.actual"
done
if (( $(wc -c < longlist.mjs) >= 3 * $(wc -c < shortlist.mjs) )); then
  echo 'Doubling list pattern length tripled the generated JS size' >&2
  exit 1
fi
cat > uncaught.stag <<'STAG'
module Custom = struct exception Stop of int end
let main : unit = raise (Custom.Stop 42)
STAG
"$host" "$compiler" compile --target=js -o uncaught.mjs uncaught.stag
for engine in interpreted compiled; do
  if [ "$engine" = interpreted ]; then
    command=("$host" "$compiler" run uncaught.stag)
  else
    command=(node uncaught.mjs)
  fi
  if "${command[@]}" > uncaught.out 2> uncaught.err; then
    echo "$engine swallowed an unhandled exception" >&2
    exit 1
  fi
  grep -Fq 'Uncaught exception Uncaught.Custom.Stop' uncaught.err
done
cat > uncaught_local.stag <<'STAG'
let main : unit =
  let module Local = struct exception Boom of int end in
  raise (Local.Boom 7)
STAG
"$host" "$compiler" compile --target=js -o uncaught_local.mjs uncaught_local.stag
for engine in interpreted compiled; do
  if [ "$engine" = interpreted ]; then
    command=("$host" "$compiler" run uncaught_local.stag)
  else
    command=(node uncaught_local.mjs)
  fi
  if "${command[@]}" > uncaught_local.out 2> uncaught_local.err; then
    echo "$engine swallowed an unhandled local exception" >&2
    exit 1
  fi
  grep -Fq 'Uncaught exception Uncaught_local.Local.Boom' uncaught_local.err
done
for i in -1 1 9223372036854775807; do
  printf 'let read i = [|7|].[i]\nlet _ = print_int (read (%s))\n' "$i" > bounds.stag
  "$host" "$compiler" compile --target=js -o bounds.mjs bounds.stag
  for engine in interpreted compiled; do
    if [ "$engine" = interpreted ]; then
      command=("$host" "$compiler" run bounds.stag)
    else
      command=(node bounds.mjs)
    fi
    if "${command[@]}" > bounds.out 2> bounds.err; then
      echo "$engine accepted out-of-bounds index $i" >&2
      exit 1
    fi
    grep -Fq 'index out of bounds' bounds.err
  done
done
check_integer_fault() {
  local expression=$1 message=$2
  printf 'let _ = match %s with _ -> () | exception _ -> ()\n' "$expression" > invalid.stag
  "$host" "$compiler" compile --target=js -o invalid.mjs invalid.stag
  if node invalid.mjs > invalid.out 2>invalid.err; then
    echo "JS accepted $expression" >&2
    exit 1
  fi
  grep -Fq "$message" invalid.err
}
check_integer_fault 'Unsafe.Int.lsr (-1) 64' 'Unsafe.Int.lsr: shift amount out of range 0..63'
check_integer_fault 'Unsafe.Int.udiv 1 0' 'Unsafe.Int.udiv: division by zero'
check_integer_fault 'Unsafe.Int.srem (-9223372036854775808) (-1)' 'Unsafe.Int.srem: signed remainder overflow'
echo 'JS byte strings, overflow, deep calls, alternative bindings and collections passed'
