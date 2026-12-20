#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
host=$PWD/bootstrap/node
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
  git -c core.fileMode=true diff --no-index --exit-code --no-ext-diff --no-textconv "$out/sink" vendor/sink
fi
if [[ -n ${STDLIB_ROOT:-} ]]; then
  mkdir "$out/stdlib-pin"
  git -C "$STDLIB_ROOT" archive "$stdlib" stdlib | tar -x -C "$out/stdlib-pin"
  git -c core.fileMode=true diff --no-index --exit-code --no-ext-diff --no-textconv "$out/stdlib-pin/stdlib" vendor/stdlib
fi
"$exe" compile --target=js check_layers -o "$out/layers.mjs"
node "$out/layers.mjs" frontend/*/stag backends/*/stag build_system/*/stag cli/*/stag vendor/sink/stag
"$exe" compile --target=js syntax_corpus -o "$out/corpus.mjs"
node frontend/syntax_test/corpus/run.mjs "$out/corpus.mjs" > "$out/corpus.json"
echo 'All Stag 2 sources and interfaces parsed cleanly'
"$exe" compile --target=js probe -o "$out/a.mjs"
"$exe" compile --target=js probe -o "$out/b.mjs"
cmp "$out/a.mjs" "$out/b.mjs"
printf 'console.log(42)\n' > "$out/input"
test "$(node "$out/a.mjs" "$out/input" "$out/output.mjs")" = 3
cmp "$out/input" "$out/output.mjs"
test "$(node "$out/output.mjs")" = 42
echo 'JS node, layout, reproducible emission, arguments and file I/O passed'

"$exe" compile --target=js stag2 -o "$out/stag2.mjs"
"$exe" compile --target=js stag2_build -o "$out/stag2_build.mjs"
bash build_system/build_app/test.sh "$out/stag2_build.mjs" "$out/build-project"
mkdir "$out/macros-project"
cp -R stag-project frontend/macros frontend/macros_test "$out/macros-project/"
(cd "$out/macros-project" && "$host" "$out/stag2_build.mjs" test macros_test)
echo 'Stag 2 expanded and tested its own binding macros'
python3 -B bootstrap/update-stdlib.py --check
bash bootstrap/test-stdlib.sh "$out/stag2.mjs" "$out/stdlib"
bash backends/js_test/run.sh "$out/stag2.mjs" "$out/js_test"
if [[ -n ${STAG2_JIT:-} ]]; then
  export STAG2_JIT="$(cd "$(dirname "$STAG2_JIT")" && pwd)/$(basename "$STAG2_JIT")"
  "$exe" compile --target=js native_ir_probe -o "$out/ir.mjs"
  node "$out/ir.mjs" > "$out/cycle.ll"
  for runtime in c_runtime/libstag_rt.a stag_runtime/libstag_rt_stag.a; do
    export STAG2_RUNTIME="$root/_build/default/$runtime"
    name=$(basename "$runtime")
    bash backends/native_emit_test/run.sh "$out/stag2.mjs" "$STAG2_JIT" "$STAG2_RUNTIME" "$out/native-$name"
    bash backends/native_emit_test/project.sh "$out/stag2_build.mjs" "$out/project-$name"
    bash backends/native_emit_test/ir.sh "$out/cycle.ll" "$out/native-$name"
  done
fi
(
  cd "$out/js_test"
  mkdir reference
  cd reference
  touch stag-project
  printf '(executable (name main))\n' > stag
  for name in places exceptions modes integers scalars implicits offsets variants records arrays; do
    cp "../$name.stag" main.stag
    "$exe" compile --target=js main -o "$PWD/main.mjs"
    node main.mjs > reference.out
    cmp reference.out "../$name.actual"
  done
)
cd "$out"
printf 'let id x = x\n' > example.stag
printf "val id : 'a -> 'a\n" > example.stagi
"$host" stag2.mjs parse example.stag example.stagi
printf 'let x =' > bad.stag
status=0
"$host" stag2.mjs parse bad.stag 2>actual || status=$?
test "$status" = 1
printf 'bad.stag:1:8: syntax: Expected an expression\n' > expected
diff -u expected actual
printf 'let _ = 1\nlet _ = 2\n' > duplicate.stag
status=0
"$host" stag2.mjs check duplicate.stag 2>actual || status=$?
test "$status" = 1
printf 'duplicate.stag:2:5: duplicate-value: Duplicate value\n' > expected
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
"$host" stag2.mjs run main.stag math.stagi math.stag > interpreted
diff -u expected interpreted
"$host" stag2.mjs compile --target=js -o main.mjs math.stag main.stag math.stagi
node main.mjs > compiled
diff -u expected compiled
printf 'let bad = Math.hidden\n' > hidden.stag
status=0
"$host" stag2.mjs check math.stag math.stagi hidden.stag 2>actual || status=$?
test "$status" = 1
grep -F 'unbound-value' actual
cat > render.stag <<'STAG'
module type S = sig type t val show : t -> string val prefix : string end
let render {M : S} (x : M.t) = String.append M.prefix (M.show x)
STAG
cat > render.stagi <<'STAG'
module type S = sig type t val prefix : string val show : t -> string end
val render : {M : S} -> M.t -> string
STAG
cat > client.stag <<'STAG'
implicit module Numbers : Render.S with type t = int = struct
  type t = int
  let prefix = "number "
  let show = Int.to_string
end
let main = print_endline (Render.render 42)
STAG
printf 'number 42\n' > expected
"$host" stag2.mjs run client.stag render.stag render.stagi > interpreted
diff -u expected interpreted
"$host" stag2.mjs compile --target=js -o client.mjs client.stag render.stag render.stagi
node client.mjs > compiled
diff -u expected compiled
cat > records.stag <<'STAG'
type pair = {left : int; right : int}
let mark n = print_int n; n
let original = {right = mark 2; left = mark 1}
let changed = {original with left = mark 3}
let sum pair = match pair with {left = x; right = y} -> Int.add x y
let print_original = print_int original.left
let print_changed = print_int (sum changed)
STAG
printf '21315' > expected
"$host" stag2.mjs run records.stag > interpreted
diff -u expected interpreted
"$host" stag2.mjs compile --target=js -o records.mjs records.stag
node records.mjs > compiled
diff -u expected compiled
cat > library.stag <<'STAG'
module Cell = struct
  type t = Cell of int
  let hidden = 40
  let make n = Cell (Int.add hidden n)
  let get x = match x with Cell n -> n
end
module Alias = Cell
STAG
cat > library.stagi <<'STAG'
module Cell : sig
  type t
  val make : int -> t
  val get : t -> int
end
module Alias = Cell
STAG
cat > client.stag <<'STAG'
module Library = struct let answer = 1 end
module C = .Library.Cell
let value = .Library.Alias.make Library.answer
let _ = print_int (Int.add (C.get value) Library.answer)
STAG
printf '42' > expected
"$host" stag2.mjs run client.stag library.stagi library.stag > interpreted
diff -u expected interpreted
"$host" stag2.mjs compile --target=js -o client.mjs client.stag library.stag library.stagi
node client.mjs > compiled
diff -u expected compiled
printf 'let bad = Library.Alias.hidden\n' > hidden.stag
status=0
"$host" stag2.mjs check library.stag library.stagi hidden.stag 2>actual || status=$?
test "$status" = 1
grep -Fq 'unbound-value' actual
cat > views.stag <<'STAG'
module A = struct let x = 20 end
module type S = sig module B = A end
module M : sig
  module A : sig val x : int end
  module type S = sig module B = A end
end = struct
  module A = struct let x = 22 end
  module type S = sig module B = A end
end
STAG
cat > use.stag <<'STAG'
module P : Views.S = struct module B = Views.A end
module Q : Views.M.S = struct module B = Views.M.A end
let _ = print_int (Int.add P.B.x Q.B.x)
STAG
"$host" stag2.mjs run use.stag views.stag > interpreted
diff -u expected interpreted
"$host" stag2.mjs compile --target=js -o use.mjs views.stag use.stag
node use.mjs > compiled
diff -u expected compiled
cat > signals.stag <<'STAG'
module Source = struct
  exception Change of int
  let emit n = raise (Change n)
end
module Alias = Source
let mut count = 0
let bump n = count <- Int.add count n
STAG
cat > signals.stagi <<'STAG'
module Source : sig
  exception Change of int
  val emit : int -> unit
end
module Alias = Source
val count : int
val bump : int -> unit
STAG
cat > receive.stag <<'STAG'
exception Change of int
let main =
  match Signals.Source.emit 42 with
  | () -> print_int 0
  | exception Change _ -> print_int 1
  | exception Signals.Alias.Change n -> Signals.bump n; print_int Signals.count
STAG
"$host" stag2.mjs run receive.stag signals.stagi signals.stag > interpreted
diff -u expected interpreted
"$host" stag2.mjs compile --target=js -o receive.mjs signals.stagi receive.stag signals.stag
node receive.mjs > compiled
diff -u expected compiled
printf 'let bad = Signals.count <- 1\n' > write.stag
status=0
"$host" stag2.mjs check signals.stag signals.stagi write.stag 2>actual || status=$?
test "$status" = 1
grep -Fq 'read-only' actual
echo 'Stag 2 sealed imports, nested modules, initialisation, exceptions, mutation and JS emission passed'
