#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "$0")/native-tools.sh"
bash bootstrap/prepare.sh --clean
if [[ -e .git ]]; then bash bootstrap/test-prepare.sh; fi
host=$PWD/bootstrap/node
export STAG2_LIBDIR="$PWD"
source bootstrap/pins
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
export STAG_CACHE_DIR="$out/cache"

# Compare effective V8 limits because they include more than old space.
(
  unset NODE_OPTIONS
  probe='require("node:v8").getHeapStatistics().heap_size_limit'
  expected=$(node --max-old-space-size=4096 -p "$probe")
  actual=$("$host" -p "$probe")
  test "$actual" = "$expected"
  touch "$out/--max-old-space-size.cjs"
  export NODE_OPTIONS="--require=\"$out/--max-old-space-size.cjs\""
  actual=$("$host" -p "$probe")
  test "$actual" = "$expected"
  export NODE_OPTIONS="$NODE_OPTIONS \"--max-old-space-size=512\""
  expected=$(node -p "$probe")
  actual=$("$host" -p "$probe")
  test "$actual" = "$expected"
  check_child_heap() {
    expected=$(node "$@" -p "$probe")
    actual=$("$host" -e '
      require("node:child_process").execFileSync(process.execPath,
        process.argv.slice(1), {stdio: "inherit"})
    ' -- "$@" -p "$probe")
    test "$actual" = "$expected"
  }
  check_child_heap
  check_child_heap --max-old-space-size=768
)

STAG_CACHE=0 "$host" bootstrap/seed/stag2_build.mjs compile --target=js -o "$out/gen1.mjs" stag2_build
STAG_CACHE=0 "$host" "$out/gen1.mjs" compile --target=js -o "$out/gen2.mjs" stag2_build
if cmp -s "$out/gen1.mjs" "$out/gen2.mjs"; then
  build_js="$out/gen2.mjs"
else
  STAG_CACHE=0 "$host" "$out/gen2.mjs" compile --target=js -o "$out/gen3.mjs" stag2_build
  cmp "$out/gen2.mjs" "$out/gen3.mjs"
  build_js="$out/gen3.mjs"
fi
echo 'Self-hosted stag2_build fixed point passed'

"$host" "$build_js" compile --target=js -o "$out/process_batch_test.mjs" process_batch_test
"$host" "$out/process_batch_test.mjs" "$(command -v node)"
"$host" "$build_js" compile --target=js -o "$out/parallel_ir_test.mjs" parallel_ir_test
"$host" "$out/parallel_ir_test.mjs"
"$host" "$build_js" compile --target=js -o "$out/layers.mjs" check_layers
# Audit the compiler source trees even if excluded by local project settings.
find frontend backends build_system cli sink/sink \
  -type d \( -name '_*' -o -name '.*' \) -prune -o \
  -type f \( -name stag -o -name '*.stag' -o -name '*.stagi' -o -name '*.c' \) -print0 > "$out/layers.files"
layer_files=()
while IFS= read -r -d '' file; do
  layer_files+=("$file")
done < "$out/layers.files"
node "$out/layers.mjs" "${layer_files[@]}"
# The dependency rule also applies to branches outside the frontend closure.
mkdir "$out/conditional"
cat > "$out/conditional/stag" <<'EOF'
(library (name forbidden)
 (select platform ((js node) (implementation node/platform.stag) (libraries sink))))
EOF
if node "$out/layers.mjs" "${layer_files[@]}" "$out/conditional/stag" > "$out/layers.log" 2>&1; then
  echo 'Layer check accepted conditional Sink import' >&2
  exit 1
fi
grep -Fq 'forbidden imports Sink outside workspace' "$out/layers.log"
"$host" "$build_js" compile --target=js -o "$out/corpus.mjs" syntax_corpus
node frontend/syntax_test/corpus/run.mjs "$out/corpus.mjs" > "$out/corpus.json"
echo 'All Stag 2 sources and interfaces parsed cleanly'
STAG_CACHE=0 "$host" "$build_js" compile --target=js -o "$out/a.mjs" probe
STAG_CACHE=0 "$host" "$build_js" compile --target=js -o "$out/b.mjs" probe
cmp "$out/a.mjs" "$out/b.mjs"
printf 'console.log(42)\n' > "$out/input"
test "$(node "$out/a.mjs" "$out/input" "$out/output.mjs")" = 3
cmp "$out/input" "$out/output.mjs"
test "$(node "$out/output.mjs")" = 42
echo 'JS node, layout, reproducible emission, arguments and file I/O passed'

"$host" "$build_js" compile --target=js -o "$out/stag2.mjs" stag2
"$host" "$build_js" build
"$host" "$build_js" test --js -j "${STAG2_JOBS:-4}"
echo 'Default Stag 2 library and test suites passed under --js'

# The project tests exercise native benchmarks and JIT execution too.
make native-assets
# Exercise native task initialisation before the parent and workers enter Pool.main.
"$host" "$build_js" compile --target=native -O0 -j 2 -o "$out/parallel_ir_test" parallel_ir_test
"$out/parallel_ir_test"
bash cli/app/test.sh "$out/stag2.mjs" "$out/cli-project"
bash build_system/build_app/test.sh "$build_js" "$out/build-project"
bash build_system/build_app/test-platform.sh "$build_js"
"$host" "$build_js" compile --target=browser -o "$out/embedding.mjs" embedding_example
node --experimental-vm-modules harness/embedding/check.mjs "$out/embedding.mjs"
echo 'Browser-targeted Stag expression client passed without Node globals'
mkdir "$out/macros-project"
touch "$out/macros-project/stag-project"
cp -R frontend/macros frontend/macros_test "$out/macros-project/"
(cd "$out/macros-project" && "$host" "$build_js" test macros_test)
echo 'Stag 2 expanded and tested its own binding macros'
python3 -B bootstrap/update-stdlib.py --check
bash bootstrap/test-stdlib.sh "$out/stag2.mjs" "$out/stdlib"
bash backends/js_test/run.sh "$out/stag2.mjs" "$out/js_test" "$build_js"
"$host" "$build_js" test --jit native_layout_test native_ir_test native_llvm_test native_mono_test
for script in test.sh test_coroutines.sh test-n4b.sh; do
  STAG2_BUILD="$build_js" STAG2="$out/stag2.mjs" bash "backends/native_mono_test/$script"
done
# Run both manual math targets here until they support JS.
"$host" "$build_js" test --jit math math_test
"$host" "$build_js" test --jit language_tests core_tests core_derive_sexp_tests semantics_tests
echo 'All adopted language, Core, and semantic parity test suites passed under --jit'
if [[ -n ${STAG_ROOT:-} ]]; then
  root=$(cd "$STAG_ROOT" && pwd)
  test "$(git -C "$root" rev-parse HEAD)" = "$stag"
  git -C "$root" diff --quiet HEAD --
  exe=$root/_build/default/bin/stag_build/main.exe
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
  echo 'Optional Stag 1 JS reference comparison passed'
fi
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
