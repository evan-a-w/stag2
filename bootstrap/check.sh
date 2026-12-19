#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source bootstrap/pins
: "${STAG_ROOT:?Set STAG_ROOT to a built Stag checkout}"
root=$(cd "$STAG_ROOT" && pwd)
test "$(git -C "$root" rev-parse HEAD)" = "$stag"
git -C "$root" diff --quiet HEAD --
exe=$root/_build/default/bin/stag_build/main.exe
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
if [[ -n ${SINK_ROOT:-} ]]; then
  git -C "$SINK_ROOT" archive "$sink" sink | tar -x -C "$out"
  diff -ru "$out/sink" vendor/sink
fi
"$exe" compile --target=js probe -o "$out/a.mjs"
"$exe" compile --target=js probe -o "$out/b.mjs"
cmp "$out/a.mjs" "$out/b.mjs"
printf 'console.log(42)\n' > "$out/input"
test "$(node "$out/a.mjs" "$out/input" "$out/output.mjs")" = 3
cmp "$out/input" "$out/output.mjs"
test "$(node "$out/output.mjs")" = 42
echo 'JS node, layout, reproducible emission, arguments and file I/O passed'

"$exe" compile --target=js stag2 -o "$out/stag2.mjs"
bash js_test/run.sh "$out/stag2.mjs" "$out/js_test"
cd "$out"
printf 'let id x = x\n' > example.stag
printf "val id : 'a -> 'a\n" > example.stagi
node stag2.mjs parse example.stag example.stagi
printf 'let x =' > bad.stag
status=0
node stag2.mjs parse bad.stag 2>actual || status=$?
test "$status" = 1
printf 'bad.stag:1:8: syntax: Expected an expression\n' > expected
diff -u expected actual
echo 'Stag 2 parse and diagnostic smoke tests passed'

cat > math.stag <<'STAG'
let offset x y = Int.add x y
let hidden = 101
STAG
printf 'val offset : int -> int -> int\n' > math.stagi
cat > main.stag <<'STAG'
type result = Answer of int | Unknown
let even n = match Int.equal n 0 with true -> true | false -> odd (Int.sub n 1)
let odd n = match Int.equal n 0 with true -> false | false -> even (Int.sub n 1)
let add = Math.offset 40
let print r =
  match r with
  | Answer n -> print_endline (Int.to_string n)
  | Unknown -> print_endline "unknown"
let _ = print answer
let answer =
  print_endline "once";
  match even 1000 with
  | true -> Answer (add 2)
  | false -> Unknown
STAG
printf 'once\n42\n' > expected
node stag2.mjs run main.stag math.stagi math.stag > interpreted
diff -u expected interpreted
node stag2.mjs compile --target=js -o main.mjs math.stag main.stag math.stagi
node main.mjs > compiled
diff -u expected compiled
printf 'let bad = Math.hidden\n' > hidden.stag
status=0
node stag2.mjs check math.stag math.stagi hidden.stag 2>actual || status=$?
test "$status" = 1
grep -F 'unbound-value' actual
echo 'Stag 2 sealed imports, initialisation, interpretation and JS emission passed'
