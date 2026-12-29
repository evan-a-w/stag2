#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "$0")/../.." && pwd)
compiler=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
host=$repo_root/bootstrap/node
build_driver=${3:-$repo_root/bootstrap/seed/stag2_build.mjs}
build_driver=$(cd "$(dirname "$build_driver")" && pwd)/$(basename "$build_driver")
jobs=${STAG2_JOBS:-4}
if [[ ! $jobs =~ ^[1-9][0-9]*$ ]]; then
  echo 'STAG2_JOBS must be a positive integer' >&2
  exit 2
fi
mkdir -p "$2"
for name in places exceptions modes integers scalars implicits offsets variants records arrays; do
  cp "$(dirname "$0")/$name.stag.in" "$2/$name.stag"
done
for name in record_shadow code structure contexts coroutines sealed_frames local_exceptions staging runtime_edge; do
  cp "$(dirname "$0")/stag2/$name.stag.in" "$2/$name.stag"
done
cd "$2"

run_parallel() {
  local worker=$1 task_name pid failed=0
  shift
  local -a pids=()
  for task_name in "$@"; do
    (
      trap 'echo "JS test fixture failed: $task_name" >&2' ERR
      set -E
      "$worker" "$task_name"
    ) &
    pids+=("$!")
    if (( ${#pids[@]} >= jobs )); then
      wait "${pids[0]}" || failed=1
      pids=("${pids[@]:1}")
    fi
  done
  for pid in "${pids[@]}"; do
    wait "$pid" || failed=1
  done
  return "$failed"
}

cat > staging.expected <<'EXPECTED'
staged42
15
rt_42
123
720
42
55
66
42
32
17
528
17
35
25
88
EXPECTED
cat > runtime_edge.expected <<'EXPECTED'
11,ok,101,202,33
7,70,77,mutated,31,ctor,212
proto:1|ctor:c|toStr:2|valOf|hasOwn:T|cls:3|def
256,32640,24,0,128,255,128,255,-1,-1
-9223372036854775808,-9223372036854775808,0,-9223372036854775808,-4611686018427387904,0,-2,-9223372036854775808,-4611686018427387904,-2,-9223372036854775808,0,1,4611686018427387904,-1,-4611686018427387904,-9223372036854775808,4611686018427387904,2,1
EXPECTED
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
writeFileSync('latin1.expected', bytes);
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
let even n =
  match Int.equal n 0 with
  | true -> 1
  | false -> odd (Int.sub n 1)
let odd n =
  match Int.equal n 0 with
  | true -> 0
  | false -> even (Int.sub n 1)
let count n =
  match Int.equal n 0 with
  | true -> 0
  | false -> Int.add 1 (count (Int.sub n 1))
let fns = [||]
let collect n =
  match Int.equal n 0 with
  | true -> ()
  | false ->
    Array.push fns (fun _ -> n);
    collect (Int.sub n 1)
let _ = collect 5
let captured = Int.add (fns.[0] ()) (fns.[4] ())
let tail = print_endline (Int.to_string (countdown 20000))
let mutual = print_endline (Int.to_string (even 50000))
let shallow = print_endline (Int.to_string (count 1000))
let cap_out = print_endline (Int.to_string captured)
let overflow = print_endline (Int.to_string (Int.add 9223372036854775807 1))
STAG
printf '0\n1\n1000\n6\n-9223372036854775808\n' > recursion.expected

cat > deep_nontail.stag <<'STAG'
let count n =
  match Int.equal n 0 with
  | true -> 0
  | false -> Int.add 1 (count (Int.sub n 1))
let deep = print_endline (Int.to_string (count 20000))
STAG
printf '20000\n' > deep_nontail.expected

cat > handle_bounce.stag <<'STAG'
exception Boom of int
let ping n =
  match Int.equal n 0 with
  | true -> raise (Boom 99)
  | false -> pong (Int.sub n 1)
let pong n =
  match Int.equal n 0 with
  | true -> raise (Boom 77)
  | false -> ping (Int.sub n 1)
let caught =
  match ping 30001 with
  | x -> x
  | exception Boom n -> n
let _ = print_endline (Int.to_string caught)
STAG
printf '77\n' > handle_bounce.expected

cat > global_tail_fail.stag <<'STAG'
exception Init_fail of int
let step n =
  match Int.equal n 0 with
  | true -> raise (Init_fail 42)
  | false -> step_other (Int.sub n 1)
let step_other n =
  match Int.equal n 0 with
  | true -> raise (Init_fail 43)
  | false -> step (Int.sub n 1)
let read_once _ =
  match bad with
  | x -> x
  | exception Init_fail n -> n
let first = print_endline (Int.to_string (read_once ()))
let second = print_endline (Int.to_string (read_once ()))
let done_ : unit = exit 0
let bad = step 20000
STAG
printf '42\n42\n' > global_tail_fail.expected

cat > tail_stress.stag <<'STAG'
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

let init_list n =
  let loop i acc =
    match Int.equal i 0 with
    | true -> acc
    | false -> loop (Int.sub i 1) (Cons (Box.make (i, acc)))
  in
  loop n []

let map_tr f xs =
  let loop rest acc =
    match rest with
    | [] -> Core.List.rev acc
    | Cons *(x, tail) -> loop tail (Cons (Box.make (f x, acc)))
  in
  loop xs []

let fold_tr f acc xs =
  match xs with
  | [] -> acc
  | Cons *(x, tail) -> fold_tr f (f acc x) tail

let head_or d xs =
  match xs with
  | [] -> d
  | Cons *(x, _) -> x

let xs = init_list 100000
let doubled = map_tr (fun x -> Int.mul x 2) xs
let rev_doubled = Core.List.rev doubled
let total = fold_tr Int.add 0 rev_doubled

let main =
  print_endline (Int.to_string (even 500000));
  print_endline (Int.to_string (odd 500001));
  print_endline (Int.to_string (even 500001));
  print_endline (Int.to_string (sum_loop 2000000 0));
  print_endline (Int.to_string (Core.List.length rev_doubled));
  print_endline (Int.to_string (head_or 0 doubled));
  print_endline (Int.to_string (head_or 0 rev_doubled));
  print_endline (Int.to_string total)
STAG
printf '1\n1\n0\n2000001000000\n100000\n2\n200000\n10000100000\n' > tail_stress.expected

run_compiled() {
  local name=$1
  "$host" "$compiler" compile --target=js -o "$name.mjs" "$name.stag"
  if [ "$name" = deep_nontail ]; then
    "$host" "$name.mjs" > "$name.actual"
  else
    node "$name.mjs" > "$name.actual"
  fi
  cmp "$name.expected" "$name.actual"
}
run_parallel run_compiled bytes recursion handle_bounce global_tail_fail tail_stress deep_nontail

cat > ext_cb.stag <<'STAG'
external invoke : (int -> int) -> int -> int = "invoke" [@@js]
external invoke_dyn : ('a -> 'b) -> 'a -> 'b = "invokeDyn" [@@js]
let even n =
  match Int.equal n 0 with
  | true -> 1
  | false -> odd (Int.sub n 1)
let odd n =
  match Int.equal n 0 with
  | true -> 0
  | false -> even (Int.sub n 1)
let first = print_endline (Int.to_string (invoke even 30000))
let second = print_endline (Int.to_string (invoke_dyn even 30001))
STAG
printf '1\n0\n' > ext_cb.expected
"$host" "$compiler" compile --target=js -o ext_cb.mjs ext_cb.stag
node --input-type=module -e '
  globalThis.__stag_externals = {
    invoke: (f, n) => f(n),
    invokeDyn: (f, x) => f(x),
  };
  await import("./ext_cb.mjs");
' > ext_cb.actual
cmp ext_cb.expected ext_cb.actual

cat > ext_bad_scalar.stag <<'STAG'
external bad_a : int = "badA" [@@js]
external bad_b : int = "badB" [@@js]
let _ =
  match Int.add bad_a bad_b with
  | n -> print_endline (Int.to_string n)
  | exception _ -> print_endline "caught"
STAG
"$host" "$compiler" compile --target=js -o ext_bad_scalar.mjs ext_bad_scalar.stag
if node --input-type=module -e '
  globalThis.__stag_externals = { badA: "1", badB: "2" };
  await import("./ext_bad_scalar.mjs");
' > ext_bad_scalar.out 2> ext_bad_scalar.err; then
  echo "JS accepted non-bigint FFI scalars in saturated Int.add" >&2
  exit 1
fi
grep -Fq 'Invalid primitive argument' ext_bad_scalar.err

cat > ext_boxed.stag <<'STAG'
external boxed_int : box[int] = "boxedInt" [@@js]
external coerce : 'a -> 'b = "id" [@@js]
let _ =
  print_endline (Int.to_string boxed_int.*);
  let p : ptr[int] = coerce boxed_int in
  p.* <- 99
STAG
"$host" "$compiler" compile --target=js -o ext_boxed.mjs ext_boxed.stag
if node --input-type=module -e '
  globalThis.__stag_externals = { boxedInt: { $box: 42n }, id: x => x };
  await import("./ext_boxed.mjs");
' > ext_boxed.out 2> ext_boxed.err; then
  echo "JS allowed mutation through an imported box[int]" >&2
  exit 1
fi
printf '42\n' > ext_boxed.expected
cmp ext_boxed.expected ext_boxed.out
grep -Fq 'Read-only pointer' ext_boxed.err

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
run_both() {
  local name=$1
  "$host" "$compiler" run "$name.stag" > "$name.interpreted"
  cmp "$name.expected" "$name.interpreted"
  run_compiled "$name"
}
run_parallel run_both exceptions places modes integers scalars implicits offsets variants records record_shadow arrays code structure contexts coroutines sealed_frames local_exceptions staging runtime_edge either wide collections shortlist longlist
# A specialised projection may run without the original length test.
cp arrays.mjs pattern_bounds.mjs
cat >> pattern_bounds.mjs <<'JS'

import {strict as checkBounds} from 'node:assert';
const readElement = (a, i) => binding(patternElement(a, i));
const probeArray = new StagArray([12n, 99n]);
checkBounds.equal(readElement(probeArray, 1), 99n);
arrayDrop(probeArray);
checkBounds.throws(() => readElement(probeArray, 1), /Invalid pattern binding/);
checkBounds.equal(readElement(probeArray, 0), 12n);
arrayClear(probeArray);
checkBounds.throws(() => readElement(probeArray, 0), /Invalid pattern binding/);
checkBounds.throws(() => readElement(null, 0), /Invalid pattern binding/);
JS
"$host" pattern_bounds.mjs > pattern_bounds.actual
cmp arrays.expected pattern_bounds.actual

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
  local tag=$1 expression=$2 message=$3
  printf 'let _ = match %s with _ -> () | exception _ -> ()\n' "$expression" > "invalid_$tag.stag"
  "$host" "$compiler" compile --target=js -o "invalid_$tag.mjs" "invalid_$tag.stag"
  if node "invalid_$tag.mjs" > "invalid_$tag.out" 2>"invalid_$tag.err"; then
    echo "JS accepted $expression" >&2
    exit 1
  fi
  grep -Fq "$message" "invalid_$tag.err"
}
check_integer_fault lsr64 'Unsafe.Int.lsr (-1) 64' 'Unsafe.Int.lsr: shift amount out of range 0..63'
check_integer_fault lsl64 'Unsafe.Int.lsl 1 64' 'Unsafe.Int.lsl: shift amount out of range 0..63'
check_integer_fault lslneg 'Unsafe.Int.lsl 1 (-1)' 'Unsafe.Int.lsl: shift amount out of range 0..63'
check_integer_fault asr64 'Unsafe.Int.asr 1 64' 'Unsafe.Int.asr: shift amount out of range 0..63'
check_integer_fault udiv0 'Unsafe.Int.udiv 1 0' 'Unsafe.Int.udiv: division by zero'
check_integer_fault urem0 'Unsafe.Int.urem 1 0' 'Unsafe.Int.urem: division by zero'
check_integer_fault sdiv0 'Unsafe.Int.sdiv 1 0' 'Unsafe.Int.sdiv: division by zero'
check_integer_fault sdivmin 'Unsafe.Int.sdiv (-9223372036854775808) (-1)' 'Unsafe.Int.sdiv: signed division overflow'
check_integer_fault sremmin 'Unsafe.Int.srem (-9223372036854775808) (-1)' 'Unsafe.Int.srem: signed remainder overflow'

# Host runtime edge cases: exit range, NUL path Sys_error, raw Latin-1 file I/O
cat > exit_bad.stag <<'STAG'
let _ : unit = exit 300
STAG
"$host" "$compiler" compile --target=js -o exit_bad.mjs exit_bad.stag
status=0
node exit_bad.mjs > exit_bad.out 2> exit_bad.err || status=$?
test "$status" = 1
grep -Fq 'exit 300: the exit code must be in 0..255' exit_bad.err

cat > nul_path.stag <<'STAG'
let _ =
  match read_file "bad\000path" with
  | _ -> print_endline "WRONG"
  | exception Sys_error msg -> print_endline msg
STAG
"$host" "$compiler" compile --target=js -o nul_path.mjs nul_path.stag
node nul_path.mjs > nul_path.actual
grep -Fq 'NUL' nul_path.actual

cat > latin1_io.stag <<'STAG'
let buf = Core.Buffer.create ()
let fill i =
  match Int.lt i 256 with
  | false -> ()
  | true ->
    Core.Buffer.add_char buf (Char.of_code i);
    fill (Int.add i 1)
let _ =
  fill 0;
  let data = Core.Buffer.contents buf in
  write_file "latin1_roundtrip.bin" data;
  let back = read_file "latin1.expected" in
  print_endline (match String.equal data back with true -> "roundtrip_ok" | false -> "roundtrip_bad")
STAG
"$host" "$compiler" compile --target=js -o latin1_io.mjs latin1_io.stag
latin_dir=$(mktemp -d "$PWD/latin1.XXXXXXXX")
cp latin1.expected "$latin_dir/"
(cd "$latin_dir" && node ../latin1_io.mjs) > latin1_io.actual
printf 'roundtrip_ok\n' > latin1_io.expected
cmp latin1_io.expected latin1_io.actual
cmp latin1.expected "$latin_dir/latin1_roundtrip.bin"

# JS externals, nested relative import paths, percent-encoding of special/UTF-8 filenames,
# duplicate/missing export diagnostics, and unsupported C external diagnostic
mkdir -p ext_proj/shared "ext_proj/app/dir?q" "ext_proj/app/café" ext_proj/dist/nested
touch ext_proj/stag-project
cat > ext_proj/shared/util.mjs <<'JS'
export const greeting = "hello-from-js";
export function getAnswer() { return 42n; }
export function addMul(a, b, c) { return (a + b) * c; }
export function polyId(x) { return x; }
export function makeOpt(flag, x) { return flag ? { $tag: "Some", _0: x } : { $tag: "None" }; }
export function sumArr(a) {
  let s = 0n;
  for (let i = 0; i < a.$len; i++) s += a.$buf[i];
  return s;
}
export function callOnce(f, x) { return f(x); }
export function callTwo(f, a, b) { return f(a, b); }
export function callThunk(f) { return f(); }
export let liveCount = 10n;
export function bumpLive(delta) { liveCount += delta; }
export const sharedUnused = 1n;
JS
printf 'export const spaceMsg = "space-ok";\nexport const sharedUnused = 2n;\n' > "ext_proj/app/my ext.mjs"
printf 'export const hashMsg = "hash-ok";\n' > "ext_proj/app/ext#1.mjs"
printf 'export const pctMsg = "pct-ok";\n' > "ext_proj/app/file%20name.mjs"
printf 'export const queryMsg = "query-ok";\n' > "ext_proj/app/dir?q/ext.mjs"
printf 'export const utf8Msg = "cafe-ok";\n' > "ext_proj/app/café/ext.mjs"
cat > ext_proj/app/stag <<'STANZA'
(executable
 (name ext_app)
 (js_externals
  ../shared/util.mjs
  "my ext.mjs"
  "ext#1.mjs"
  "file%20name.mjs"
  "dir?q/ext.mjs"
  "café/ext.mjs"))
STANZA
cat > ext_proj/app/main.stag <<'STAG'
external greeting : string = "greeting" [@@js]
external get_answer : unit -> int = "getAnswer" [@@js]
external add_mul : int -> int -> int -> int = "addMul" [@@js]
external poly_id : 'a -> 'a = "polyId" [@@js]
external make_opt : bool -> 'a -> option['a] = "makeOpt" [@@js]
external sum_arr : array[int] -> int = "sumArr" [@@js]
external call_once : (int -> int) -> int -> int = "callOnce" [@@js]
external call_two : (int -> int -> int) -> int -> int -> int = "callTwo" [@@js]
external call_thunk : (unit -> int) -> int = "callThunk" [@@js]
external live_count : int = "liveCount" [@@js]
external bump_live : int -> unit = "bumpLive" [@@js]
external space_msg : string = "spaceMsg" [@@js]
external hash_msg : string = "hashMsg" [@@js]
external pct_msg : string = "pctMsg" [@@js]
external query_msg : string = "queryMsg" [@@js]
external utf8_msg : string = "utf8Msg" [@@js]

let add a b = Int.add a b
let bounce_even n = match Int.equal n 0 with true -> 42 | false -> bounce_odd (Int.sub n 1)
let bounce_odd n = match Int.equal n 0 with true -> 99 | false -> bounce_even (Int.sub n 1)

let _ =
  print_endline greeting;
  let unit_fn = get_answer in
  print_endline (Int.to_string (unit_fn ()));
  print_endline (Int.to_string (add_mul 2 3 4));
  let f1 = add_mul 10 in
  let f2 = f1 5 in
  print_endline (Int.to_string (f2 3));
  print_endline (poly_id "poly-ok");
  print_endline (Int.to_string (poly_id 999));
  (match make_opt true "yes" with Some s -> print_endline s | None -> print_endline "none");
  (match make_opt false "no" with Some s -> print_endline s | None -> print_endline "none");
  print_endline (Int.to_string (sum_arr [|10; 20; 30; 40|]));
  print_endline (Int.to_string (call_once (add 10) 32));
  print_endline (Int.to_string (call_once bounce_even 200));
  print_endline (Int.to_string (call_two add 19 23));
  print_endline (Int.to_string (call_thunk (fun _ -> bounce_even 100)));
  print_endline (Int.to_string live_count);
  bump_live 5;
  print_endline (Int.to_string live_count);
  print_endline (Core.String.concat "|" [space_msg; hash_msg; pct_msg; query_msg; utf8_msg])
STAG
(
  cd ext_proj
  STAG_CACHE=0 "$host" "$build_driver" compile --target=js -o dist/nested/ext_app.mjs ext_app
  node dist/nested/ext_app.mjs > ext_app.actual
)
cat > ext_proj/ext_app.expected <<'EXPECTED'
hello-from-js
42
20
45
poly-ok
999
yes
none
100
42
42
42
42
10
15
space-ok|hash-ok|pct-ok|query-ok|cafe-ok
EXPECTED
cmp ext_proj/ext_app.expected ext_proj/ext_app.actual

# Duplicate export collision fails cleanly at lookup, missing export fails cleanly
mkdir -p ext_dup
touch ext_dup/stag-project
printf 'export const dup = 1n;\n' > ext_dup/a.mjs
printf 'export const dup = 2n;\n' > ext_dup/b.mjs
printf '(executable (name dup_app) (js_externals a.mjs b.mjs))\n' > ext_dup/stag
cat > ext_dup/main.stag <<'STAG'
external dup : int = "dup" [@@js]
let _ = print_endline (Int.to_string dup)
STAG
(
  cd ext_dup
  STAG_CACHE=0 "$host" "$build_driver" compile --target=js -o dup_app.mjs dup_app
  if node dup_app.mjs > dup.out 2> dup.err; then
    echo "JS accepted duplicate external export" >&2
    exit 1
  fi
  grep -Fq 'duplicate JS external export: dup' dup.err
)

cat > missing_ext.stag <<'STAG'
external no_such_fn : int = "noSuchFn" [@@js]
let _ = print_endline (Int.to_string no_such_fn)
STAG
"$host" "$compiler" compile --target=js -o missing_ext.mjs missing_ext.stag
if node missing_ext.mjs > missing_ext.out 2> missing_ext.err; then
  echo "JS accepted missing external" >&2
  exit 1
fi
grep -Fq 'missing JS external: noSuchFn' missing_ext.err

# Unsupported C external (missing [@@js]) produces clean check diagnostic
cat > bad_c_ext.stag <<'STAG'
external c_abs : int -> int = "labs"
let _ = print_endline (Int.to_string (c_abs (-5)))
STAG
if "$host" "$compiler" check bad_c_ext.stag > bad_c_ext.out 2> bad_c_ext.err; then
  echo "Compiler accepted unsupported non-js external" >&2
  exit 1
fi
grep -Fq 'unsupported-external' bad_c_ext.err

# Symlinked project root canonicalization for js_externals
if [[ ! -L ext_proj_link ]]; then
  ln -s ext_proj ext_proj_link
fi
[[ ext_proj_link -ef ext_proj ]]
(
  cd ext_proj_link
  STAG_CACHE=0 "$host" "$build_driver" compile --target=js -o "$PWD/dist/nested/sym_app.mjs" ext_app
  node "$PWD/dist/nested/sym_app.mjs" > "$PWD/sym_app.actual"
)
cmp ext_proj/ext_app.expected ext_proj/sym_app.actual

cat > stdin_io.stag <<'STAG'
let hex_digit n = String.sub "0123456789abcdef" (Int.band n 15) 1
let hex_bytes s =
  let loop i acc =
    match Int.equal i (String.length s) with
    | true -> String.concat "" (Core.List.rev acc)
    | false ->
      let c = Char.code (String.get s i) in
      let pair = String.append (hex_digit (Unsafe.Int.lsr c 4)) (hex_digit c) in
      loop (Int.add i 1) (Cons (Box.make (pair, acc)))
  in
  loop 0 []

let loop (_ : unit) =
  match read_line () with
  | exception Sys_error message -> print_endline message
  | None ->
    print_endline "EOF";
    flush ()
  | Some line ->
    print_string "LINE:";
    print_endline (hex_bytes line);
    flush ();
    loop ()

let _ = loop ()
STAG
"$host" "$compiler" compile --target=js -o stdin_io.mjs stdin_io.stag
cat > stdin_io.expected <<'EXPECTED'
LINE:61
LINE:62
LINE:
LINE:0080ff
LINE:6c6173740d
EOF
EXPECTED
printf 'EOF\n' > stdin_empty.expected
check_stdin() {
  printf 'a\nb\r\n\n\x00\x80\xff\nlast\r' | "$@" > stdin_io.actual
  cmp stdin_io.expected stdin_io.actual
  "$@" </dev/null > stdin_empty.actual
  cmp stdin_empty.expected stdin_empty.actual
  if [[ $(uname -s) == Linux ]]; then
    printf 'stdin: EISDIR\n' > stdin_error.expected
    "$@" < . > stdin_error.actual
    cmp stdin_error.expected stdin_error.actual
  fi
}
check_stdin node stdin_io.mjs
# Exercise the shared message fallback when the host supplies no error code.
node --input-type=module > stdin_uncoded.actual <<'JS'
import fs from 'node:fs'
import {syncBuiltinESMExports} from 'node:module'
const read = fs.readSync
fs.readSync = (fd, ...args) => {
  if (fd === 0) throw new Error('input unavailable')
  return read(fd, ...args)
}
syncBuiltinESMExports()
await import('./stdin_io.mjs')
JS
printf 'stdin: input unavailable\n' > stdin_uncoded.expected
cmp stdin_uncoded.expected stdin_uncoded.actual
check_stdin "$host" "$compiler" run stdin_io.stag
(
  project=$(mktemp -d "$PWD/stdin-project.XXXXXXXX")
  cp stdin_io.stag "$project/main.stag"
  cp stdin_io.expected stdin_empty.expected "$project/"
  cd "$project"
  touch stag-project
  printf '(executable (name stdin_io))\n' > stag
  check_stdin "$host" "$build_driver" exec --interpreter stdin_io
)
echo 'JS byte strings, overflow, deep calls, alternative bindings and collections passed'
