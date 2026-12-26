#!/usr/bin/env bash
set -euo pipefail
compiler=$(realpath "$1")
host=$(cd "$(dirname "$0")/../.." && pwd)/bootstrap/node
driver=("$compiler")
if [[ $compiler == *.mjs ]]; then driver=("$host" "$compiler"); fi
mkdir "$2"
cd "$2"

"${driver[@]}" lsp --help >lsp-help
grep -Fq -- '--stdio' lsp-help

printf 'let show = print_endline\n' > helper.stag
printf 'let _ = Core.List.iter Helper.show (argv ())\n' > main.stag
sources=(main.stag helper.stag)
"${driver[@]}" run "${sources[@]}" > actual
test ! -s actual
"${driver[@]}" run "${sources[@]}" -- > actual
test ! -s actual
args=('two words' '' '-flag' '--' 'not-a-file.stag')
printf '%s\n' "${args[@]}" > expected
"${driver[@]}" run "${sources[@]}" -- "${args[@]}" > actual
cmp expected actual
"${driver[@]}" compile --target=js -o main.mjs "${sources[@]}"
"$host" main.mjs "${args[@]}" > compiled
cmp expected compiled

status=0
"${driver[@]}" run -- main.stag > actual 2>err || status=$?
test "$status" = 2
grep -Fq 'usage: stag2' err
echo 'CLI argument forwarding passed'

# Nested modules cannot impersonate the embedding library's compilation unit.
cat > native_live.stag <<'STAG'
module Backend = struct
  external busy : int -> int = "native_embed_instance_is_busy"
end
let _ = print_int (Backend.busy 1)
STAG
if "${driver[@]}" compile --target=llvm -o spoof.ll native_live.stag 2>err; then
  echo "unexpected embedding adapter import" >&2
  exit 1
fi
grep -Fq 'conflicting-c-symbol' err

cat > foreign.stag <<'STAG'
external identity : int -> int = "identity" [@@js]
let before = print_int 1
let result = identity 42
STAG
reject_foreign() {
  local status=0
  "${driver[@]}" "$@" foreign.stag >actual 2>err || status=$?
  test "$status" -eq 1
  test ! -s actual
  grep -Fq 'foreign.stag:3:14: unsupported-external:' err
}
reject_foreign run
reject_foreign run --jit
reject_foreign compile --target=llvm -o foreign.ll
reject_foreign compile --target=native -o foreign
echo 'Standalone JS dependency checks passed'

# A quoted result requires both provider seals to forward the dictionary.
cat > nested.stag <<'STAG'
module type Render = sig type t val render : t -> <string>{} end
implicit module Number : Render with type t = int = struct
  type t = int let render (_ : int) = .< "42" >.
end
module Outer : sig
  implicit module Render_list {A : Render} : Render with type t = list[A.t]
end = struct
  implicit module Render_list {A : Render} : Render with type t = list[A.t] = struct
    type t = list[A.t]
    let render (xs : t) = match xs with Nil -> .< "" >. | Cons *(x, _) -> A.render x
  end
end
let display {R : Render} (x : R.t) = R.render x
let result = Stag.Code.run (display {Outer.Render_list} [1])
let _ = print_endline result
STAG
"${driver[@]}" run nested.stag > actual
grep -qx 42 actual

if [[ -n ${STAG2_JIT:-} ]]; then
  for level in -O0 -O1 -O2 -O3; do
    "${driver[@]}" compile --target=native "$level" -o native "${sources[@]}"
    ./native "${args[@]}" > actual
    cmp expected actual
    "${driver[@]}" run --jit "$level" "${sources[@]}" -- -O4 > actual
    grep -qx -- -O4 actual
  done
fi
"${driver[@]}" compile --target=llvm -o out.ll "${sources[@]}"
test -s out.ll

cat > exitcode.stag <<'STAG'
let _ : unit = print_endline "exiting"; exit 7
STAG
cat > fail.stag <<'STAG'
let _ : unit = raise (Failure "boom-cli")
STAG
if [[ $compiler == *.mjs ]]; then
  for flag in --vm --background-jit; do
    status=0
    "${driver[@]}" run "$flag" "${sources[@]}" >actual 2>err || status=$?
    test "$status" -eq 1
    grep -Fq 'requires a native stag2 binary' err
  done
  echo 'JS --vm/--background-jit graceful rejection passed'
else
  "${driver[@]}" run --vm "${sources[@]}" -- "${args[@]}" > actual
  cmp expected actual
  "${driver[@]}" run --background-jit -O2 "${sources[@]}" -- "${args[@]}" > actual
  cmp expected actual
  status=0
  "${driver[@]}" run --vm exitcode.stag > actual || status=$?
  test "$status" -eq 7
  grep -qx exiting actual
  status=0
  "${driver[@]}" run --background-jit -O1 exitcode.stag > actual || status=$?
  test "$status" -eq 7
  grep -qx exiting actual
  status=0
  "${driver[@]}" run --vm fail.stag > actual 2>err || status=$?
  test "$status" -eq 1
  grep -Fq 'boom-cli' err
  status=0
  "${driver[@]}" run --background-jit -O2 fail.stag > actual 2>err || status=$?
  test "$status" -eq 1
  grep -Fq 'boom-cli' err
  echo 'Native --vm and --background-jit CLI execution passed'
fi

for flags in 'compile --target=llvm -O2 -o bad' 'check --unknown' 'parse --jit' '-O2 run --jit' 'run -o -O4' 'run --jit -O4' 'run -O0' 'run --vm -O2' 'run --vm --jit' 'run --vm --background-jit' 'run --jit --background-jit' 'run --background-jit -O4' 'check -O2' 'compile --target=js -O1 -o bad' 'run --jit -O1 -O2'; do
  status=0
  "${driver[@]}" $flags "${sources[@]}" 2>err || status=$?
  test "$status" = 2
  grep -Fq 'usage: stag2' err
done
