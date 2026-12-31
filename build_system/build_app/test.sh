#!/usr/bin/env bash
set -euo pipefail
compiler=$1
host=$(cd "$(dirname "$0")/../.." && pwd)/bootstrap/node
mkdir "$2"
cd "$2"

run_build() {
  case $compiler in
    *.mjs) "$host" "$compiler" "$@" ;;
    *) "$compiler" "$@" ;;
  esac
}

reject() {
  local message=$1
  shift
  local status=0
  run_build "$@" >out 2>err || status=$?
  test "$status" = 1
  grep -Fq "$message" err
}

reject 'No stag-project' build
touch stag-project
mkdir bin test .ignored _ignored
printf 'invalid\n' > .ignored/stag
printf 'invalid\n' > _ignored/stag
ln -s . loop

# The library lives under a non-UTF-8 directory name on byte-oriented hosts.
node --input-type=module <<'JS'
import {mkdirSync, writeFileSync} from 'node:fs'
const directory = process.platform === 'darwin' ? Buffer.from('máth') : Buffer.from([109, 255])
mkdirSync(directory)
const write = (file, contents) =>
  writeFileSync(Buffer.concat([directory, Buffer.from('/' + file)]), contents)
write('stag', '(library (name math))\n')
write('ops.stag', 'let add x y = Int.add x y\nlet hidden = 0\n')
write('ops.stagi', 'val add : int -> int -> int\n')
JS
printf '(executable (name demo) (libraries math))\n' > bin/stag
printf 'let _ = print_endline (Int.to_string (Math.Ops.add 40 2))\n' > bin/main.stag
printf '(test (name checks) (libraries math))\n' > test/stag
printf 'let n = Math.Ops.add 1 2\n' > test/check.stag

(
  export STAG_CACHE=1 STAG_CORE_BUNDLE=1 STAG2_CORE_BUNDLE="$PWD/bundle"
  status=0
  run_build export-core --offline >out 2>err || status=$?
  test "$status" = 2
  grep -Fq 'usage:' err
  run_build --offline export-core bundle
  run_build export-core second
  diff -r bundle second
  printf 'let _ = print_endline (Core.Int.to_string (Core.List.length [1; 2]))\n' > bin/main.stag
  check_bundle() {
    export STAG_CACHE_DIR="$PWD/cache-$1"
    run_build compile -j "${3:-1}" --target=js -o actual.mjs demo
    cmp reference.mjs actual.mjs
    if [[ $2 == hit ]]; then
      test ! -d "$STAG_CACHE_DIR/v1/t0"
    else
      test -d "$STAG_CACHE_DIR/v1/t0"
    fi
  }
  STAG_CACHE=0 STAG_CORE_BUNDLE=0 run_build compile -j 1 --target=js -o reference.mjs demo
  chmod -R a-w bundle
  trap 'chmod -R u+w bundle' EXIT
  check_bundle valid hit
  STAG_CACHE=1 check_bundle parallel hit 2
  STAG_CACHE=0 check_bundle ephemeral hit 2

  cli="$(dirname "$compiler")/stag2"
  standalone=("$cli")
  if [[ $compiler == *.mjs ]]; then
    cli="$cli.mjs"
    standalone=("$host" "$cli")
  fi
  if [[ -f $cli ]]; then
    STAG_CORE_BUNDLE=0 "${standalone[@]}" check bin/main.stag
    "${standalone[@]}" check bin/main.stag
  fi

  # On Linux, observe actual opens by the parent and worker processes.
  # STAG_CACHE_DIR alone can't tell us anything about ephemeral stores.
  if [[ $compiler != *.mjs ]] && command -v strace >/dev/null && strace -o /dev/null true 2>/dev/null; then
    for side in left right; do
      echo 'let n = Core.List.length [1; 2]' >"bin/$side.stag"
    done
    STAG_CACHE=0 strace -f -s 0 -yy -e trace=openat,renameat -o trace "$compiler" compile -j 2 --target=js -o parallel.mjs demo
    awk -v dir="$STAG2_CORE_BUNDLE/" '
      index($0, dir) && /\.s2bc/ && /O_RDONLY/ { readers[$1] = 1 }
      /\/t0(\/|>)/ && /O_(WRONLY|RDWR|CREAT)|renameat\(/ { writes++ }
      END { exit (length(readers) < 2 || writes > 0) }
    ' trace
    rm bin/left.stag bin/right.stag
  fi
  STAG_CORE_BUNDLE=0 check_bundle disabled miss
  diff -r bundle second
  chmod -R u+w bundle
  printf bad > bundle/manifest
  check_bundle malformed miss
  bundle_fixture() {
    node --input-type=module - "$@" <<'JS'
import fs from 'node:fs'
import {createHash} from 'node:crypto'
const sha = s => createHash('sha256').update(s).digest('hex')
const [, , mode, key] = process.argv
const [, header, ...entries] = fs.readFileSync('second/manifest', 'utf8').split('\n')
const fields = header.split(' ')
switch (mode) {
  case 'file': {
    const entry = entries.find(line => line.split(' ')[0] === key)
    console.log(sha(entry) + '.s2bc')
    process.exit(0)
  }
  case 'stale': fields[3] = sha('stale'); break
  case 'schema': fields[0] = 'obsolete'; break
  case 'format': fields[2] = '0'; break
  case 'duplicate': entries.push(entries[0]); break
  case 'trailing': entries.push('junk'); break
  case 'traversal': entries.push('../outside ' + sha('')); break
  case 'empty': entries.push(' ' + sha('')); break
  case 'bad-hash': entries.push('Other ' + sha('').toUpperCase()); break
  case 'checksum': break
  default: throw Error(mode)
}
const payload = [fields.join(' '), ...entries].join('\n')
const checksum = mode === 'checksum' ? sha('bad') : sha(payload)
fs.writeFileSync('bundle/manifest', checksum + '\n' + payload)
JS
  }
  for mode in stale schema format duplicate trailing traversal empty bad-hash checksum; do
    bundle_fixture "$mode"
    check_bundle "$mode" miss
  done
  cp second/manifest bundle/manifest
  for key in '<prelude>' Int; do
    file=$(bundle_fixture file "$key")
    printf truncated > "bundle/$file"
    check_bundle "corrupt-$key" miss
    rm "bundle/$file"
    check_bundle "missing-$key" miss
    cp "second/$file" bundle/
  done
)
printf 'let _ = print_endline (Int.to_string (Math.Ops.add 40 2))\n' > bin/main.stag
cd bin
run_build build
printf '42\n' > expected
run_build exec demo > actual
cmp expected actual
run_build compile --target=js -o 'compiled output.mjs' demo
node 'compiled output.mjs' > actual
cmp expected actual
run_build compile demo --target=js
node demo.mjs > actual
cmp expected actual
cp main.stag original-main
# A flat array lowers to a long chain of lets. Emitting it must not consume
# one native stack frame per element.
(
  node -e 'console.log("let _ = print_endline (Int.to_string (Array.length [|" + Array(3500).fill("1").join(";") + "|]))")' > main.stag
  run_build compile --target=js -o flat.mjs demo
  printf '3500\n' > flat.expected
  node flat.mjs > flat.actual
  cmp flat.expected flat.actual
)
# Only the tail following -- belongs to the program, even on a cache hit.
printf 'let _ = Core.List.iter print_endline (argv ())\n' > main.stag
run_build exec demo > actual
test ! -s actual
printf '%s\n' 'two words' '' '--jit' '--' > expected_args
run_build exec demo -- 'two words' '' '--jit' '--' > actual
cmp expected_args actual
mv original-main main.stag
reject 'Expected an executable' exec math
reject 'Unknown executable' exec missing
reject 'Unknown test or library' test missing
reject 'is an executable' test demo
run_build promote

# Root-relative exclusions prune only the selected directory. Nested
# projects otherwise participate in the parent build and keep their own root.
(
  mkdir _discovery
  cd _discovery
  mkdir -p dep/native/broken dep/native_extra other/native "name with spaces"
  touch dep/stag-project
  printf '(library (name included))\n' > dep/native_extra/stag
  printf 'let n = 40\n' > dep/native_extra/value.stag
  printf '(library (name other))\n' > other/native/stag
  printf 'let n = 2\n' > other/native/value.stag
  printf 'invalid\n' > dep/native/broken/stag
  printf 'invalid\n' > "name with spaces/stag"
  printf '(executable (name root) (libraries included other))\n' > stag
  printf 'let _ = print_int (Int.add Included.Value.n Other.Value.n)\n' > main.stag
  printf '(ignored_dirs dep/native "name with spaces")\n' > stag-project
  run_build build
  result=$(run_build exec root)
  test "$result" = 42
  printf '(ignored_dirs ../dep)\n' > stag-project
  reject invalid-project build
  printf '(ignored_dirs dep/native)\n(ignored_dirs "name with spaces")\n' > stag-project
  run_build build
  printf '(executable (name nested))\n' > dep/native/broken/stag
  printf 'let _ = print_int 7\n' > dep/native/broken/main.stag
  result=$(cd dep && run_build exec nested)
  test "$result" = 7
)

# Keep expensive tests discoverable, buildable and explicitly runnable.
(
  mkdir -p _manual/slow _manual/regular
  cd _manual
  printf '(test (name slow))\n' > slow/stag
  printf '(test (name regular))\n' > regular/stag
  printf 'let%%expect_test "slow" = print_int 42; [%%expect {| 0 |}]\n' > slow/example.stag
  printf 'let%%expect_test "regular" = ()\n' > regular/example.stag
  printf '(manual_tests slow)\n(test_timeout slow js 60m)\n' > stag-project
  run_build build
  run_build test
  run_build test --js
  reject expect-mismatch test --js slow
  cp _stag/slow/example.stag.corrected saved
  run_build test
  cmp saved _stag/slow/example.stag.corrected
  cp saved slow/example.stag
  run_build test --js slow
  test ! -e _stag/slow/example.stag.corrected
  printf '(manual_tests missing)\n' > stag-project
  reject invalid-project test
  printf '(test_timeout slow interpreter 1ms)\n' > stag-project
  printf 'let loop n = match Int.equal n 0 with true -> () | false -> loop (Int.sub n 1)\nlet%%expect_test "bounded" = loop 100000\n' > slow/example.stag
  reject test-timeout test --interpreter slow
  run_build test --js slow

  # A finite worker delay also bounds the test if the coordinator loses the deadline.
  echo '(test (name slow) (js_externals delay.mjs))' > slow/stag
  cat > slow/delay.mjs <<'JS'
export function delay() {
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 5000)
}
JS
  cat > slow/example.stag <<'STAG'
external delay : unit -> unit = "delay" [@@js]
let%expect_test "bounded" = delay ()
STAG
  echo '(test_timeout slow js 2s)' > stag-project
  reject 'JS test worker timed out (suite 0)' test --js slow
  echo '(test_timeout slow js 60s)' > stag-project
  run_build test --js slow
)

# A library is cached as one unit even when its files recurse. Check the
# interpreter and generated program against the same expected result.
(
  mkdir _recursive
  cd _recursive
  touch stag-project
  mkdir pair app
  echo '(library (name pair))' > pair/stag
  echo '(executable (name parity) (libraries pair))' > app/stag
  cat > pair/a.stag <<'STAG'
let f n = match Int.equal n 0 with true -> 7 | false -> B.g (Int.sub n 1)
STAG
  cat > pair/b.stag <<'STAG'
let g n = match Int.equal n 0 with true -> 8 | false -> A.f (Int.sub n 1)
STAG
  echo 'let _ = print_int (Pair.A.f 5); print_int (Pair.B.g 5)' > app/main.stag
  printf '87' > expected
  for interfaces in none a both b; do
    case "$interfaces" in
      a) echo 'val f : int -> int' > pair/a.stagi ;;
      both) echo 'val g : int -> int' > pair/b.stagi ;;
      b) rm pair/a.stagi ;;
    esac
    run_build exec parity > actual
    cmp expected actual
    run_build compile --target=js -o parity.mjs parity
    node parity.mjs > actual
    cmp expected actual
  done
  echo '(library (name pair) (libraries other))' > pair/stag
  mkdir other
  echo '(library (name other) (libraries pair))' > other/stag
  echo 'let x = 1' > other/x.stag
  reject 'dependency-cycle' exec parity
)

# Two clients share a stale dependency. Checking the library last must
# preserve its correction, and an independent target must also be promoted.
(
  mkdir _inline
  cd _inline
  touch stag-project
  mkdir shared first second separate both
  echo '(library (name shared))' > shared/stag
  for client in first second; do
    echo "(test (name $client) (libraries shared))" > "$client/stag"
    echo 'let n = .Shared.Values.x' > "$client/check.stag"
  done
  cat > shared/values.stag <<'STAG'
include%inline .~[Stag.Toplevel.let_ "x" [] (Stag.Expr.int 42)]
end%inline
STAG
  cat > separate/check.stag <<'STAG'
module%inline M = .~[Stag.Toplevel.let_ "y" [] (Stag.Expr.int 7)]
end%inline
let n = M.y
STAG
  echo '(library (name separate))' > separate/stag
  echo '(test (name both) (libraries shared separate))' > both/stag
  echo 'let n = Separate.Check.n' > both/check.stag
  reject 'stale-inline' test both
  test "$(grep -c 'stale-inline' err)" = 2
  test -f _stag/shared/values.stag.corrected
  test -f _stag/separate/check.stag.corrected
  cp shared/values.stag stale
  cp _stag/shared/values.stag.corrected shared/values.stag
  reject 'stale-inline' test both
  test ! -e _stag/shared/values.stag.corrected
  mv stale shared/values.stag
  mkdir broken
  echo '(test (name broken) (libraries nonexistent))' > broken/stag
  echo 'let n = 1' > broken/check.stag
  reject 'stale-inline' test missing broken both
  grep -Fq 'Unknown test or library missing' err
  grep -Fq 'nonexistent' err
  # Block one output path. The other library must still get a correction.
  mv _stag/separate _stag/saved
  touch _stag/separate
  rm _stag/shared/values.stag.corrected
  reject 'stale-inline' test both
  test -f _stag/shared/values.stag.corrected
  rm _stag/separate
  mv _stag/saved _stag/separate
  reject 'stale-inline' test first second both shared separate
  test "$(grep -c 'stale-inline' err)" = 2
  grep -Fxq '  let x = 42' _stag/shared/values.stag.corrected
  grep -Fxq '  let y = 7' _stag/separate/check.stag.corrected
  run_build promote
  grep -Fxq '  let x = 42' shared/values.stag
  grep -Fxq '  let y = 7' separate/check.stag
  run_build test first second both shared separate
  # A blocked client has not rechecked its own stale expansion.
  cp both/check.stag client-original
  cat >> both/check.stag <<'STAG'
include%inline .~[Stag.Toplevel.let_ "z" [] (Stag.Expr.int 3)]
end%inline
STAG
  reject 'stale-inline' test both
  cp _stag/both/check.stag.corrected client-fix
  cp shared/values.stag shared-original
  echo 'let bad = missing' >> shared/values.stag
  reject 'unbound-value' test both
  cmp client-fix _stag/both/check.stag.corrected
  mv shared-original shared/values.stag
  mv client-original both/check.stag
  run_build test both
  test ! -e _stag/both/check.stag.corrected
  echo 'let%expect_test "library" = print_int 1; [%expect {| 2 |}]' >> shared/values.stag
  reject 'expect-mismatch' test shared
  cp _stag/shared/values.stag.corrected expected-library
  run_build test both
  cmp expected-library _stag/shared/values.stag.corrected
  # The expectation source stays unchanged. Only its dependency changes.
  echo 'let n = 0' > separate/input.stag
  echo 'let%expect_test "depends" = print_int Separate.Input.n; [%expect {| 1 |}]' > both/a.stag
  echo 'let%expect_test "still fails" = print_int 3; [%expect {| 4 |}]' > both/b.stag
  reject 'expect-mismatch' test both
  test -f _stag/both/a.stag.corrected
  test -f _stag/both/b.stag.corrected
  echo 'let n = 1' > separate/input.stag
  reject 'expect-mismatch' test both
  test ! -e _stag/both/a.stag.corrected
  test -f _stag/both/b.stag.corrected
  echo 'let n = 0' > both/b.stag
  run_build test both
  test ! -e _stag/both/b.stag.corrected
  echo '(library (name shared) (compiled_only))' > shared/stag
  run_build test --interpreter shared | grep -Fq 'tests skipped'
  cmp expected-library _stag/shared/values.stag.corrected
  # Default --native runs (compiled_only) tests instead of skipping them.
  reject 'expect-mismatch' test shared
)

# A stale generated interface follows the same guarded promotion as tests.
cat > ../test/check.stag <<'STAG'
let a = 1
include .~[Stag.Toplevel.let_ "b" [] (Stag.Code.erase .< 2 >.)]
module M = struct
  include .~[Stag.Toplevel.let_ "answer" [] (Stag.Code.erase .< 42 >.)]
end
let c = 3
STAG
printf '[%%%%generated]\n' > ../test/check.stagi
reject 'stale-generated' test checks
cat > expected_api <<'STAG'
[%%generated
  val a : int @@ const
  val b : int @@ const
  module M : sig
    val answer : int @@ const
  end
  val c : int @@ const
]
STAG
cmp expected_api ../_stag/test/check.stagi.corrected
run_build promote
cmp expected_api ../test/check.stagi
run_build test checks
rm ../test/check.stagi

# Select roots before lowering. The unused helper must not impose a JS
# requirement on native programs or an unrelated benchmark argument.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  echo '(executable (name demo) (js_externals host.mjs))' > stag
  echo 'export const identity = x => x' > host.mjs
  mkdir retained
  check_entries() {
    local entries=("$STAG_CACHE_DIR"/v1/t2/*/*.s2bc)
    test "${#entries[@]}" -eq "$1"
    for entry in "${entries[@]}"; do
      if [[ $mode == cold ]]; then
        ln "$entry" "retained/${entry##*/}"
      else
        test "$entry" -ef "retained/${entry##*/}"
      fi
    done
  }
  cat > main.stag <<'STAG'
external foreign : int -> int = "identity" [@@js]
let js_only x = foreign x
let before = print_int 1
let _ = print_int 2
let after = print_int 3
let arg x = Int.add x 1
let%bench "cases" n in [arg 2; js_only 3] = Int.mul n 2
let%bench "other" = 1
STAG
  run_build exec --interpreter demo > actual
  test "$(cat actual)" = 123
  run_build exec demo > actual
  test "$(cat actual)" = 123
  run_build compile --target=llvm -o demo.ll demo
  test -s demo.ll
  for mode in cold warm; do
    run_build bench 'cases/arg 2' >out
    grep -Fq 'demo/cases/arg 2 ' out
    test "$(wc -l < out)" -eq 1
    run_build bench other >out
    grep -Fq 'demo/other ' out
    test "$(wc -l < out)" -eq 1
    run_build bench absent >out
    test ! -s out
    reject 'main.stag:2:17: unsupported-external:' bench 'cases/js_only 3'
    check_entries 1
  done
  run_build bench --jit 'cases/arg 2' >out
  grep -Fq 'demo/cases/arg 2 ' out
  run_build bench --interpreter 'cases/arg 2' >out
  grep -Fq 'demo/cases/arg 2 ' out
  echo 'let final = print_int (js_only 42)' >>main.stag
  run_build compile --target=js -o demo.mjs demo
  reject 'main.stag:2:17: unsupported-external:' exec --interpreter demo
  reject 'main.stag:2:17: unsupported-external:' exec demo
  test ! -s out
  reject 'main.stag:2:17: unsupported-external:' compile --target=llvm -o bad.ll demo
  echo '(test (name checks) (js_externals host.mjs))' > stag
  echo 'let%expect_test "ordinary" = print_int 1; [%expect {| 1 |}]' > first.stag
  cat > main.stag <<'STAG'
external foreign : int -> int = "identity" [@@js]
let%expect_test "use js" = print_int (foreign 42); [%expect {| 42 |}]
STAG
  reject 'main.stag:2:39: unsupported-external:' test --interpreter checks
  reject 'main.stag:2:39: unsupported-external:' test checks
  reject 'main.stag:2:39: unsupported-external:' test --jit checks
  run_build test --js checks
)

# Parallel and serial checking must agree on type identity across a
# diamond, diagnostic order, and emitted bytes without a shared disk cache.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=0 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  mkdir base left right app
  echo '(library (name base))' >base/stag
  echo 'type t = Value of int' >base/data.stag
  echo '(library (name left) (libraries base))' >left/stag
  echo 'let x = Base.Data.Value 21' >left/source.stag
  echo 'val x : Base.Data.t' >left/source.stagi
  echo '(library (name right) (libraries base))' >right/stag
  echo 'let read x = match x with Base.Data.Value n -> n' >right/sink.stag
  # A second fork after the join forces the scheduler to rebuild a pool
  # with the checked dependencies from the first pool.
  mkdir bridge east west
  echo '(library (name bridge) (libraries left right))' >bridge/stag
  echo 'let n = Right.Sink.read Left.Source.x' >bridge/result.stag
  for side in east west; do
    echo "(library (name $side) (libraries bridge))" >"$side/stag"
    echo 'let n = Bridge.Result.n' >"$side/result.stag"
  done
  echo '(executable (name diamond) (libraries east west))' >app/stag
  echo 'let _ = print_int (Int.add East.Result.n West.Result.n)' >app/main.stag
  for jobs in 1 2; do
    run_build compile --target=js -j "$jobs" -o "diamond-$jobs.mjs" diamond
    test "$(node "diamond-$jobs.mjs")" = 42
  done
  cmp diamond-1.mjs diamond-2.mjs
  test ! -e "$STAG_CACHE_DIR"
  STAG_CACHE=1 run_build compile --target=js -j 2 -o cached.mjs diamond
  cmp cached.mjs diamond-1.mjs
  # A fresh parallel diamond includes a prechecked interface. The serial
  # path must reproduce the same key from decoded groups and missing sidecars.
  (
    export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/native-cache"
    compile_diamond() {
      run_build compile --target=llvm -j "$1" -o "$2.ll" diamond
    }
    compile_diamond 4 original
    ln native-cache/v1/t3-code/*/*.s2bc original-code
    mkdir saved
    entries=(native-cache/v1/t1-sem/*/*.s2bc)
    test "${#entries[@]}" -eq 7
    for entry in "${entries[@]}"; do ln "$entry" "saved/${entry##*/}"; done
    echo '(* comment *)' >>app/main.stag
    compile_diamond 1 shifted
    cmp original.ll shifted.ll
    for entry in "${entries[@]}"; do test "$entry" -ef "saved/${entry##*/}"; done
    current=(native-cache/v1/t1-sem/*/*.s2bc)
    test "${#current[@]}" -eq 8
    mv native-cache/v1/t1-sem saved-sidecars
    echo >>app/main.stag
    compile_diamond 1 fallback
    cmp original.ll fallback.ll
    rebuilt=(native-cache/v1/t1-sem/*/*.s2bc)
    test "${#rebuilt[@]}" -eq 7
    # Only dependencies have the same Tier 1 key across the app edits.
    dependency=
    for entry in "${rebuilt[@]}"; do
      if test -f "saved/${entry##*/}"; then
        dependency=$entry
        break
      fi
    done
    test -n "$dependency"
    cp "$dependency" intact
    printf truncated >"$dependency"
    echo >>app/main.stag
    compile_diamond 4 repaired
    cmp original.ll repaired.ll
    cmp intact "$dependency"
    codes=(native-cache/v1/t3-code/*/*.s2bc)
    test "${#codes[@]}" -eq 1
    test "${codes[0]}" -ef original-code
  )
  echo 'let n = Int.add 1 Bridge.Result.n' >east/result.stag
  STAG_CACHE=1 run_build compile --target=js -j 2 -o edited.mjs diamond
  test "$(node edited.mjs)" = 43
  echo 'let x = missing_left' >left/source.stag
  echo 'let read x = missing_right' >right/sink.stag
  for jobs in 1 2; do
    reject 'unbound-value' compile --target=js --jobs="$jobs" diamond
    cp err "errors-$jobs"
  done
  cmp errors-1 errors-2
)

# Asymmetric 3-way -> join -> 2-way -> serial-tail graph exercises
# leading serial prefix, full-join worker retirement, narrower regrowth,
# and serial tail checking inside a single pool lifecycle.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=0 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  mkdir base w1 w2 w3 join v1 v2 tail app
  echo '(library (name base))' >base/stag
  echo 'let seed = 10' >base/v.stag
  for i in 1 2 3; do
    echo "(library (name w$i) (libraries base))" >"w$i/stag"
    echo "let n = Int.add Base.V.seed $i" >"w$i/v.stag"
  done
  echo '(library (name join) (libraries w1 w2 w3))' >join/stag
  echo 'let sum = Int.add W1.V.n (Int.add W2.V.n W3.V.n)' >join/v.stag
  for i in 1 2; do
    echo "(library (name v$i) (libraries join))" >"v$i/stag"
    echo "let n = Int.add Join.V.sum $i" >"v$i/v.stag"
  done
  echo '(library (name tail) (libraries v1 v2))' >tail/stag
  echo 'let total = Int.add V1.V.n V2.V.n' >tail/v.stag
  echo '(executable (name multi) (libraries tail))' >app/stag
  echo 'let _ = print_int Tail.V.total' >app/main.stag
  for jobs in 1 3; do
    run_build compile --target=js -j "$jobs" -o "multi-$jobs.mjs" multi
    test "$(node "multi-$jobs.mjs")" = 75
  done
  cmp multi-1.mjs multi-3.mjs
)

# Reporting a source error must not need a runtime, even on a cache miss.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG2_RUNTIME_A="$PWD/missing.a" STAG2_RUNTIME_BC="$PWD/missing.bc"
  touch stag-project
  echo '(executable (name invalid))' > stag
  echo 'let _ = unknown_value' > main.stag
  for mode in 0 1; do
    export STAG_CACHE=$mode
    reject 'unbound-value' compile --target=native invalid
    reject 'unbound-value' exec --jit invalid
  done
  echo '(test (name invalid))' > stag
  reject 'unbound-value' test --jit invalid
)

# All three O0 entrypoints consume the same LLVM artefact.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  echo '(executable (name shared))' > stag
  echo 'let _ = print_int 42' > main.stag
  run_build compile --target=llvm -o shared.ll shared
  ln "$STAG_CACHE_DIR"/v1/t3/*/*.s2bc original
  run_build compile --target=native -O0 -j 2 -o shared-bin shared
  test "$(./shared-bin)" = 42
  test "$(run_build exec --jit -O0 shared)" = 42
  entries=("$STAG_CACHE_DIR"/v1/t3/*/*.s2bc)
  test "${#entries[@]}" -eq 1
  test "${entries[0]}" -ef original
  # Explicit --codegen-units=2 must stay isolated from the single-unit entry.
  run_build compile --target=native -O0 --codegen-units=2 -o shared-two shared
  test "$(./shared-two)" = 42
  entries=("$STAG_CACHE_DIR"/v1/t3/*/*.s2bc)
  test "${#entries[@]}" -eq 2
)

# Starting from native -O0 on a small program also shares the single LLVM artefact.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  echo '(executable (name shared))' > stag
  echo 'let _ = print_int 42' > main.stag
  run_build compile --target=native -O0 -j 2 -o shared-bin shared
  test "$(./shared-bin)" = 42
  ln "$STAG_CACHE_DIR"/v1/t3/*/*.s2bc original
  run_build compile --target=llvm -o shared.ll shared
  test "$(run_build exec --jit -O0 shared)" = 42
  entries=("$STAG_CACHE_DIR"/v1/t3/*/*.s2bc)
  test "${#entries[@]}" -eq 1
  test "${entries[0]}" -ef original
)

# Multiple targets share the same job budget. Setup output must stay in
# selection order, including when a target is split across several workers.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=0
  touch stag-project
  for target in early late; do
    mkdir "$target"
    echo "(test (name $target))" > "$target/stag"
    echo "let _ = print_endline \"$target\"" > "$target/a.stag"
    echo 'let%expect_test "a" = print_int 1; [%expect {| 1 |}]' >> "$target/a.stag"
    echo 'let%expect_test "b" = print_int 2; [%expect {| 2 |}]' > "$target/b.stag"
  done
  printf 'late\nearly\n' > expected
  for backend in '' --native --interpreter --js --jit; do
    for jobs in 2 4; do
      run_build test $backend -j "$jobs" late early >actual
      cmp expected actual
    done
  done
  # A failed case in each target must yield the same ordered diagnostics
  # and byte-for-byte corrections when running interpreter suites in workers.
  for target in early late; do
    echo 'let%expect_test "mismatch" = print_int 7; [%expect {| 0 |}]' > "$target/b.stag"
  done
  reject expect-mismatch test --interpreter -j 1 late early
  cp err serial-errors
  for target in early late; do
    mv "_stag/$target/b.stag.corrected" "$target/serial"
  done
  reject expect-mismatch test --interpreter -j 4 late early
  cmp serial-errors err
  for target in early late; do
    cmp "$target/serial" "_stag/$target/b.stag.corrected"
  done
)

# A failed suite must not suppress the next file's corrections or change
# the timeout when a different job limit is selected.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  mkdir deadlines delay
  echo '(test_timeout deadlines jit 2s)' >stag-project
  echo '(test_timeout deadlines native 2s)' >>stag-project
  echo '(library (name delay) (c_sources delay.c))' >delay/stag
  echo '(test (name deadlines) (libraries delay))' >deadlines/stag
  cat >delay/delay.c <<'C'
#include <stdint.h>
#include <poll.h>
int64_t finite_delay(int64_t milliseconds) {
  return poll(0, 0, (int)milliseconds);
}
C
  echo 'external finite_delay : int -> int = "finite_delay" [@@noalloc]' >delay/api.stag
  cat >deadlines/a.stag <<'STAG'
let%expect_test "bounded" = print_int (Delay.Api.finite_delay 5000); [%expect {| 0 |}]
STAG
  echo 'let%expect_test "mismatch" = print_int 7; [%expect {| 0 |}]' >deadlines/b.stag
  for backend in --jit --native; do
    for jobs in 1 2; do
      reject 'timed out' test "$backend" -j "$jobs" deadlines
      grep -q 'expect-mismatch' err
      mv _stag/deadlines/b.stag.corrected "correction-$jobs"
    done
    cmp correction-1 correction-2
  done
)

# A native cache hit replays both files with one visible setup, even
# without an executable program or interpreter suite in the cache.
(
  scratch=$(mktemp -d)
  trap 'rm -rf "$scratch"' EXIT
  cd "$scratch"
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  echo '(test (name replay))' > stag
  cat > first.stag <<'STAG'
let _ = print_endline "setup"
let%expect_test "first" = print_int 42; [%expect {| 42 |}]
STAG
  echo 'let%expect_test "second" = print_int 7; [%expect {| 7 |}]' > second.stag
  for mode in cold warm; do
    run_build test --jit -j 2 replay >actual
    test "$(cat actual)" = setup
    test ! -d "$STAG_CACHE_DIR/v1/t2"
    entries=("$STAG_CACHE_DIR"/v1/t3/*/*.s2bc)
    test "${#entries[@]}" -eq 1
    if [[ $mode == cold ]]; then
      ln "${entries[0]}" original
    else
      test "${entries[0]}" -ef original
    fi
  done
  run_build test --jit -O1 replay >actual
  test "$(cat actual)" = setup
  entries=("$STAG_CACHE_DIR"/v1/t3/*/*.s2bc)
  test "${#entries[@]}" -eq 2
)

source_file=../test/check.stag
cat > "$source_file" <<'STAG'
let mut count = 0
let arg x =
  count <- Int.add count 1;
  match Int.equal count 1 with
  | true -> x
  | false -> raise (Failure "repeated argument")
let%bench "addition" n in [arg
    2; raise (Failure "unselected")] =
  print_endline "discarded";
  Math.Ops.add n 1
let%bench "arg-error" n in [raise (Failure "argument error")] = Int.add n 1
let%bench "label" n in [let module M = struct end in 1; 1] = n
let%bench "long" s in ["1234567890123456789012345678901234567890"] = s
let%bench "failure" = raise (Failure "benchmark error")
let%bench "after" = 3
STAG
run_build test checks >out
test ! -s out
run_build bench --interpreter 'addition/arg 2' >out
grep -Eq '^checks/addition/arg 2 [0-9]+ ns/op' out
run_build bench 'addition/arg 2' >out
grep -Eq '^checks/addition/arg 2 [0-9]+ ns/op' out
test "$(wc -l <out)" -eq 1
run_build bench 'label/let module M' long >out
grep -Fq 'checks/label/let module M = struct end in 1 ' out
grep -Fq 'checks/long/"123456789012345678901234567890123456... ' out
test "$(wc -l <out)" -eq 2
reject 'argument error' bench arg-error after
grep -Fq 'checks/after ' out
reject 'benchmark error' bench failure after
grep -Fq 'checks/after ' out
printf 'let bad = missing_value\n' > bad.stag
reject 'unbound-value' bench after
grep -Fq 'checks/after ' out
rm bad.stag
printf 'let%%bench "duplicate" n in [1;1] = n\n' > "$source_file"
reject 'Duplicate benchmark name' bench unrelated
test ! -s out
cat > "$source_file" <<'STAG'
let%bench "plain" = 1
module Other = struct let%bench "plain" = 2 end
STAG
run_build build
run_build test checks
reject 'Duplicate benchmark name' bench
test ! -s out
printf 'let%%bench "plain" = 1\n' > "$source_file"
printf 'let%%bench "plain" = 2\n' > ../test/second.stag
reject 'Duplicate benchmark name' bench
test ! -s out
rm ../test/second.stag
printf 'exception E let main : unit = raise E\n' > "$source_file"
reject 'Uncaught exception' test checks
cat > "$source_file" <<'STAG'
let main = print_endline "setup"
let mut n = 0
let%expect_test "write" = n <- 1
let%expect_test "later" = print_int n; [%expect "1"]
STAG
cat > ../test/second.stag <<'STAG'
let%expect_test "isolated" = print_int Check.n; [%expect "0"]
STAG
run_build test checks > actual
printf 'setup\n' > setup_expected
cmp setup_expected actual
rm ../test/second.stag
corrected=../_stag/test/check.stag.corrected
stamp=../_stag/test/check.stag.digest
cat > original <<'STAG'
let%expect_test "sum" =
  print_endline (Int.to_string (Math.Ops.add 40 2));
  [%expect "wrong"]
STAG
cp original "$source_file"
run_build build
run_build test math
reject '1 of 1 test(s) failed' test checks checks
test "$(grep -Fc 'test(s) failed' err)" = 1
cmp original "$source_file"
test -s "$stamp"
grep -Fq '[%expect {| 42 |}]' "$corrected"
cp "$corrected" expected_source
: > "$corrected"
reject 'has changed since' promote
cmp original "$source_file"
cp expected_source "$corrected"
printf '\n' >> "$source_file"
cp "$source_file" edited
reject 'has changed since' promote
cmp edited "$source_file"
cp original "$source_file"
run_build promote
cmp expected_source "$source_file"
test ! -e "$corrected"
test ! -e "$stamp"
run_build test
reject 'fuel-exhausted' test -fuel 0 checks
cp original "$source_file"
reject 'expect-mismatch' test
cp expected_source "$source_file"
run_build test checks
test ! -e "$corrected"
test ! -e "$stamp"
cp original "$source_file"
reject 'expect-mismatch' test checks
printf 'let n = Math.Ops.hidden\n' > ../test/check.stag
reject 'unbound-value' build
reject 'unbound-value' test
test ! -e "$corrected"
test ! -e "$stamp"
run_build exec demo > actual
cmp expected actual
run_build compile --target llvm -o demo.ll demo
grep -Fq 'define i32 @main(' demo.ll
printf '(executable (name demo) (libraries math) (js_externals host.mjs))\n' > stag
reject 'js-externals' compile --target=js demo
cat > host.mjs <<'JS'
export const answer = 40n
export const add = (x, y) => x + y
export function start() {
  if (arguments.length !== 0) throw Error("expected no arguments")
  return 1n
}
export const twice = (f, x) => f(f(x))
export const wrap = x => ({$tag: 'Got', _0: x})
export let live = 10n
export const bump = n => { live += n }
export const getPoly = () => x => x + 1n
export const id = x => x
export const unused = undefined
export const mutate = a => { a.$buf[0] += BigInt(a.$len) }
export const option = n => ({$tag: 'Some', _0: {$tag: 'Some', _0: n}})
JS
cat > main.stag <<'STAG'
type item = Got of int | Absent
external answer : int = "answer" [@@js]
external add : int -> int -> int = "add" [@@js]
external start : unit -> int = "start" [@@js]
external twice : (int -> int) -> int -> int = "twice" [@@js]
external wrap : int -> item = "wrap" [@@js]
let inc = add (start ())
let x = match wrap (twice inc answer) with Got n -> n | Absent -> 0
let main = print_endline (Int.to_string x)
STAG
run_build compile --target=js -o '../with spaces.mjs' demo
node '../with spaces.mjs' > actual
cmp expected actual
reject 'JavaScript external requires JS execution' exec demo
cat > main.stag <<'STAG'
external live : int = "live" [@@js]
external bump : int -> unit = "bump" [@@js]
external get_poly : unit -> 'a = "getPoly" [@@js]
external id : 'a -> 'a = "id" [@@js]
external unused : int = "missing" [@@js]
external mutate : array[int] -> unit = "mutate" [@@js]
external option : int -> option[option[int]] = "option" [@@js]
let loop n = match Int.equal n 0 with true -> live | false -> id loop (Int.sub n 1)
let a = [|40; 0|]
let start = live
let main =
  print_int start; bump 5; print_int (loop 30000);
  print_int (get_poly () 41);
  mutate a;
  match option a.[0] with Some (Some n) -> print_int n | _ -> ()
STAG
run_build compile --target=js demo
node demo.mjs > actual
printf '10154242' > wanted
cmp wanted actual
printf '(executable (name demo) (libraries absent))\n' > stag
reject 'unknown-library' exec demo

# A successful macro's warnings accompany both executable and backend cache hits.
(
  mkdir located_macro
  cd located_macro
  touch stag-project
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  echo '(executable (name located))' > stag
  cat > main.stag <<'STAG'
let advise (tree : Stag.Located.t) =
  match Stag.Located.children tree with
  | [rhs; _] ->
    let note = (Stag.Located.binding_span tree, "binding here") in
    let warning = Stag.Diagnostic.At (Stag.Located.span rhs, "check value", [note]) in
    Stag.Expansion.Expand (Stag.Located.syntax tree, [warning])
  | _ -> Stag.Expansion.reject (Stag.Diagnostic.at Stag.Span.Synthetic "expected a let")
let answer = let%apply.advise total = 42 in total
let _ = print_int answer
STAG
  cold=$(run_build exec --interpreter located 2>cold.err)
  test "$cold" = 42
  grep -Eq 'main\.stag:8:39: macro-warning: check value$' cold.err
  grep -Eq 'main\.stag:8:31: note: binding here$' cold.err
  test "$(wc -l < cold.err)" -eq 2
  check_warm() {
    local tier=$1
    shift
    local before=("$STAG_CACHE_DIR"/v1/"$tier"/*/*.s2bc)
    test -f "${before[0]}"
    mkdir -p retained
    for entry in "${before[@]}"; do
      ln -f "$entry" "retained/${entry##*/}"
    done
    run_build "$@" >warm.out 2>warm.err
    cmp cold.err warm.err
    local after=("$STAG_CACHE_DIR"/v1/"$tier"/*/*.s2bc)
    test "${#before[@]}" -eq "${#after[@]}"
    for entry in "${after[@]}"; do
      test "$entry" -ef "retained/${entry##*/}"
    done
  }
  check_warm t2 exec --interpreter located
  test "$(cat warm.out)" = "$cold"
  run_build exec located >native.out 2>native.err
  test "$(cat native.out)" = "$cold"
  cmp cold.err native.err
  check_warm t3 exec located
  test "$(cat warm.out)" = "$cold"
  for target in js llvm; do
    export STAG_CACHE_DIR="$PWD/cache-$target"
    run_build compile --target="$target" -o "out.$target" located 2>compile.err
    cmp cold.err compile.err
    check_warm t3 compile --target="$target" -o "out.$target" located
  done

  # Only the exact-source entry changes when diagnostic locations shift.
  (
    mkdir semantic
    cp stag main.stag semantic/
    cd semantic
    touch stag-project
    export STAG_CACHE_DIR="$PWD/cache-semantic"
    cp main.stag source
    native() {
      run_build compile --target=native -O0 --codegen-units=2 -o "$1" located 2>"$1.err"
    }
    native prime
    ln cache-semantic/v1/t3-code/*/*.s2bc code
    { echo '(* shifted *)'; cat source; } >main.stag
    native shifted
    cmp prime shifted
    grep -Eq 'main\.stag:9:39: macro-warning: check value$' shifted.err
    grep -Eq 'main\.stag:9:31: note: binding here$' shifted.err
    entries=(cache-semantic/v1/t3-code/*/*.s2bc)
    test "${#entries[@]}" -eq 1
    test "${entries[0]}" -ef code
    entries=(cache-semantic/v1/t3/*/*.s2bc)
    test "${#entries[@]}" -eq 2
    cp shifted.err cold.err
    check_warm t3 compile --target=native -O0 --codegen-units=2 -o warm located
    cmp shifted warm
    sed 's/total = 42/total = 43/' source >main.stag
    native literal
    test "$(./literal)" = 43

    # Swap checksum-valid, equally partitioned entries. New source offsets
    # force semantic lookups, and both entries must be repaired in place.
    entries=(cache-semantic/v1/t3-code/*/*.s2bc)
    test "${#entries[@]}" -eq 2
    if test "${entries[0]}" -ef code; then
      original=${entries[0]} changed=${entries[1]}
    else
      original=${entries[1]} changed=${entries[0]}
    fi
    mv "$original" swap
    mv "$changed" "$original"
    mv swap "$changed"
    echo >>main.stag
    native repaired_literal
    cmp literal repaired_literal
    { echo; cat source; } >main.stag
    native repaired_prime
    cmp prime repaired_prime
    cmp code "$original"
    printf 'truncated' >"$original"
    echo >>main.stag
    native recovered
    cmp prime recovered
    cmp code "$original"

    sed 's/Stag.Located.syntax tree/Stag.Expr.int 44/' source >main.stag
    native expanded
    test "$(./expanded)" = 44
    mv main.stag moved.stag
    native moved
    entries=(cache-semantic/v1/t3-code/*/*.s2bc)
    test "${#entries[@]}" -eq 4
    mv moved.stag main.stag
    echo 'external unused : int -> int = "example_a"' >>main.stag
    native first
    sed 's/example_a/example_b/' main.stag >second.stag.tmp
    mv second.stag.tmp main.stag
    native second
    entries=(cache-semantic/v1/t3-code/*/*.s2bc)
    test "${#entries[@]}" -eq 6
    echo 'external bad : int -> int = "malloc"' >>main.stag
    echo 'let invoke_bad = print_int (bad 42)' >>main.stag
    reject conflicting-c-symbol compile --target=native -O0 --codegen-units=2 -o bad located
    grep -Eq 'main\.stag:12:[0-9]+: conflicting-c-symbol:' err
  )
  rm -r semantic

  mkdir lib tests
  sed '$d' main.stag >lib/values.stag
  echo '(library (name measures))' >lib/stag
  echo '(test (name checks) (libraries measures))' >tests/stag
  echo '(executable (name located) (libraries measures))' >stag
  echo 'let _ = print_int Measures.Values.answer' >main.stag
  cat >tests/check.stag <<'STAG'
let%expect_test "answer" = print_int Measures.Values.answer; [%expect {| 42 |}]
let%bench "answer" = Measures.Values.answer
STAG
  run_build build 2>cold.err
  grep -Fq 'macro-warning: check value' cold.err
  test "$(wc -l < cold.err)" -eq 2
  for action in test bench; do
    export STAG_CACHE_DIR="$PWD/cache-$action"
    args=("$action" --interpreter)
    run_build "${args[@]}" >out 2>first.err
    cmp cold.err first.err
    check_warm t2 "${args[@]}"
  done
  export STAG_CACHE_DIR="$PWD/cache-native-bench"
  run_build bench >out 2>first.err
  cmp cold.err first.err
  check_warm t3 bench
  export STAG_CACHE_DIR="$PWD/cache-jit"
  run_build test --jit checks >out 2>first.err
  cmp cold.err first.err
  check_warm t3 test --jit checks
  # Single-unit native test shares the exact same t3 entry with --jit.
  check_warm t3 test checks

  # Both test targets own a Check module. Their shared dependency reports once.
  mkdir other
  echo '(test (name others) (libraries measures))' >other/stag
  for dir in tests other; do
    echo 'let result = let%apply.Measures.Values.advise x = 42 in x' >"$dir/check.stag"
  done
  export STAG_CACHE_DIR="$PWD/cache-tests"
  run_build test --interpreter checks others 2>cold.err
  test "$(grep -c 'macro-warning:' cold.err)" -eq 3
  for path in tests/check other/check lib/values; do
    grep -F "$path.stag:" cold.err | grep -Fq 'macro-warning:'
  done
  check_warm t2 test --interpreter checks others

  # Reassign the first target's old name to a newly checked client.
  echo '(test (name renamed) (libraries measures))' >tests/stag
  echo '(test (name checks) (libraries measures))' >other/stag
  echo 'let new_value = result' >>other/check.stag
  run_build test renamed checks 2>renamed.err
  cmp cold.err renamed.err

  echo 'let x = missing' >other/check.stag
  for action in 'test checks' build bench; do
    read -r -a args <<< "$action"
    reject 'unbound-value' "${args[@]}"
    test "$(grep -c 'lib/values.stag:.*macro-warning:' err)" -eq 1
  done
  echo 'let bad = missing_library_value' >>lib/values.stag
  reject 'unbound-value' bench
  test "$(grep -c 'lib/values.stag:.*macro-warning:' err)" -eq 1
  test "$(grep -c 'lib/values.stag:.*unbound-value:' err)" -eq 1
)

# Reflected patterns obey the same literal contract before and after cache reuse.
(
  mkdir scalar_splice
  cd scalar_splice
  touch stag-project
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  echo '(executable (name scalar))' > stag
  cat > main.stag <<'STAG'
let x = .~(Stag.Expr.Lit (Stag.Lit.F32 (-0f32)))
let _ = print_int (U32.to_int (F32.to_bits x))
STAG
  cold=$(run_build exec --interpreter scalar)
  test "$cold" = 2147483648
  entries=(cache/v1/t2/*/*.s2bc)
  test "${#entries[@]}" -eq 1
  ln "${entries[0]}" cold-program
  warm=$(run_build exec --interpreter scalar)
  test "$warm" = "$cold"
  test "${entries[0]}" -ef cold-program
  test "$(run_build exec scalar)" = 2147483648
  cat > main.stag <<'STAG'
let x = .~(
  let bad = Stag.Pattern.Lit (Stag.Lit.F64 (F64.div 0f64 0f64)) in
  Stag.Expr.match_ (Stag.Expr.Lit (Stag.Lit.F64 0f64))
    [(bad, Stag.Expr.int 1); (Stag.Pattern.Any, Stag.Expr.int 0)])
STAG
  reject 'Invalid generated scalar literal' exec scalar
  reject 'Invalid generated scalar literal' exec scalar
  entries=(cache/v1/t2/*/*.s2bc)
  test "${#entries[@]}" -eq 1
  test "${entries[0]}" -ef cold-program
)

# Persistent 4-tier disk cache verification. The cold, warm and corruption
# cases must use the fixture's own default cache, even under bootstrap/check.sh.
(
unset STAG_CACHE_DIR STAG_CACHE
cache_proj=$(mktemp -d)
cache_reloc=$(mktemp -d)
cache_dir="$cache_proj/shared-cache"
mkdir -p "$cache_proj/proj/lib" "$cache_proj/proj/bin" "$cache_proj/proj/sub" "$cache_proj/proj/tests"
touch "$cache_proj/proj/stag-project"
printf '(library (name greet))\n' > "$cache_proj/proj/lib/stag"
printf 'let value = 42\n' > "$cache_proj/proj/lib/v.stag"
printf '(executable (name app) (libraries greet) (js_externals ext.mjs))\n' > "$cache_proj/proj/bin/stag"
printf 'export const delta = 10n\n' > "$cache_proj/proj/bin/ext.mjs"
printf 'external delta : int = "delta" [@@js]\nlet main = print_int (Int.add Greet.V.value delta)\n' > "$cache_proj/proj/bin/main.stag"
printf '(executable (name pure_app) (libraries greet))\n' > "$cache_proj/proj/sub/stag"
printf 'let main = print_int Greet.V.value\n' > "$cache_proj/proj/sub/main.stag"
printf '(test (name suite) (libraries greet))\n' > "$cache_proj/proj/tests/stag"
printf 'let%%expect_test "ok" = print_int Greet.V.value; [%%expect "42"]\n' > "$cache_proj/proj/tests/t.stag"

(
  cd "$cache_proj/proj"
  export STAG_CORE_BUNDLE=0 # Exercise writable Tier 0 population below.
  # 1. Baseline with STAG_CACHE=0
  STAG_CACHE=0 run_build compile --target=js -o "$cache_proj/nocache-a.mjs" app
  STAG_CACHE=0 run_build compile --target=js -o "$cache_proj/proj/sub/nocache-b.mjs" app
  STAG_CACHE=0 run_build compile --target=llvm -o "$cache_proj/nocache.ll" pure_app
  STAG_CACHE=0 run_build exec pure_app > "$cache_proj/nocache.exec"
  STAG_CACHE=0 run_build test suite > "$cache_proj/nocache.test"

  # 2. Cold cached runs -> populate _stag/cache/v1/{t0,t1,t2,t3}
  run_build build
  run_build compile --target=js -o "$cache_proj/cold-a.mjs" app
  run_build compile --target=js -o "$cache_proj/proj/sub/cold-b.mjs" app
  run_build compile --target=llvm -o "$cache_proj/cold.ll" pure_app
  run_build exec pure_app > "$cache_proj/cold.exec"
  run_build test suite > "$cache_proj/cold.test"
  test -d _stag/cache/v1/t0
  test -d _stag/cache/v1/t1
  test -d _stag/cache/v1/t2
  test -d _stag/cache/v1/t3

  # 3. Warm cached runs -> byte-identical against STAG_CACHE=0
  run_build build
  run_build compile --target=js -o "$cache_proj/warm-a.mjs" app
  run_build compile --target=js -o "$cache_proj/proj/sub/warm-b.mjs" app
  run_build compile --target=llvm -o "$cache_proj/warm.ll" pure_app
  run_build exec pure_app > "$cache_proj/warm.exec"
  run_build test suite > "$cache_proj/warm.test"

  cmp "$cache_proj/nocache-a.mjs" "$cache_proj/cold-a.mjs"
  cmp "$cache_proj/nocache-a.mjs" "$cache_proj/warm-a.mjs"
  cmp "$cache_proj/proj/sub/nocache-b.mjs" "$cache_proj/proj/sub/cold-b.mjs"
  cmp "$cache_proj/proj/sub/nocache-b.mjs" "$cache_proj/proj/sub/warm-b.mjs"
  cmp "$cache_proj/nocache.ll" "$cache_proj/cold.ll"
  cmp "$cache_proj/nocache.ll" "$cache_proj/warm.ll"
  cmp "$cache_proj/nocache.exec" "$cache_proj/cold.exec"
  cmp "$cache_proj/nocache.exec" "$cache_proj/warm.exec"
  cmp "$cache_proj/nocache.test" "$cache_proj/cold.test"
  cmp "$cache_proj/nocache.test" "$cache_proj/warm.test"

  # 4. JS external -o relocation: distinct relative URLs and both execute to 52
  ! cmp -s "$cache_proj/warm-a.mjs" "$cache_proj/proj/sub/warm-b.mjs"
  node "$cache_proj/warm-a.mjs" > "$cache_proj/out-a"
  node "$cache_proj/proj/sub/warm-b.mjs" > "$cache_proj/out-b"
  printf '52' > "$cache_proj/want-52"
  cmp "$cache_proj/want-52" "$cache_proj/out-a"
  cmp "$cache_proj/want-52" "$cache_proj/out-b"

  # A parent traversal after a symlink changes the JS import base.
  mkdir -p "nested dir/child"
  ln -s "nested dir/child" link
  run_build compile --target=js -o 'link/../app.mjs' app
  node 'nested dir/app.mjs' > "$cache_proj/linked.out"
  cmp "$cache_proj/want-52" "$cache_proj/linked.out"

  printf 'invalid module\n' > 'nested dir/existing.mjs'
  ln -s 'nested dir/existing.mjs' linked.mjs
  run_build compile --target=js -o linked.mjs app
  test -L linked.mjs
  node 'nested dir/existing.mjs' > "$cache_proj/linked.out"
  cmp "$cache_proj/want-52" "$cache_proj/linked.out"
  ln -s 'nested dir/missing.mjs' intermediate.mjs
  ln -s intermediate.mjs dangling.mjs
  run_build compile --target=js -o dangling.mjs app
  test -L dangling.mjs
  node 'nested dir/missing.mjs' > "$cache_proj/linked.out"
  cmp "$cache_proj/want-52" "$cache_proj/linked.out"

  ln -s cycle-b.mjs cycle-a.mjs
  ln -s cycle-a.mjs cycle-b.mjs
  reject js-externals compile --target=js -o cycle-a.mjs app

  # The same physical traversal applies to external file specifiers.
  printf 'export const delta = 20n\n' > 'nested dir/ext.mjs'
  mv bin/stag "$cache_proj/original-stag"
  printf '(executable (name app) (libraries greet) (js_externals ../link/../ext.mjs))\n' > bin/stag
  run_build compile --target=js -o from-link.mjs app
  node from-link.mjs > "$cache_proj/from-link.out"
  printf 62 > "$cache_proj/want-62"
  cmp "$cache_proj/want-62" "$cache_proj/from-link.out"
  mv "$cache_proj/original-stag" bin/stag

  # Missing external still fails even with warm cache
  mv bin/ext.mjs bin/ext.mjs.bak
  reject 'js-externals' compile --target=js -o "$cache_proj/warm-a.mjs" app
  mv bin/ext.mjs.bak bin/ext.mjs

  # 5. promote skips _stag/cache/ cleanly
  run_build promote

  # 6. Corrupting cache entries on disk recovers cleanly
  entries="$cache_proj/entries"
  find _stag/cache/v1 -type f -name '*.s2bc' -print0 > "$entries"
  test -s "$entries"
  while IFS= read -r -d '' entry; do
    printf 'corrupt' > "$entry"
  done < "$entries"
  run_build compile --target=js -o "$cache_proj/recovered.mjs" app
  cmp "$cache_proj/nocache-a.mjs" "$cache_proj/recovered.mjs"
)

# 7. Moving a project copy to another absolute directory reuses cache keys
cp -R "$cache_proj/proj" "$cache_reloc/moved"
rm -rf "$cache_reloc/moved/_stag"
(
  cd "$cache_proj/proj"
  STAG_CACHE_DIR="$cache_dir" run_build compile --target=llvm -o "$cache_proj/orig.ll" pure_app
)
count_before=$(find "$cache_dir/v1" -name '*.s2bc' | wc -l)
(
  cd "$cache_reloc/moved"
  STAG_CACHE_DIR="$cache_dir" run_build compile --target=llvm -o "$cache_reloc/moved.ll" pure_app
)
count_after=$(find "$cache_dir/v1" -name '*.s2bc' | wc -l)
test "$count_before" -eq "$count_after"
cmp "$cache_proj/orig.ll" "$cache_reloc/moved.ll"
rm -rf "$cache_proj" "$cache_reloc"
)

# JS test runner (--js, -js, -j N, promote, bytes, exceptions, compiled_only, js_externals)
js_proj=$(mktemp -d)
mkdir -p "$js_proj/tests" "$js_proj/extlib/node_modules/my-pkg" "$js_proj/pure"
touch "$js_proj/stag-project"
printf '{"name":"my-pkg","type":"module","main":"index.mjs"}\n' > "$js_proj/extlib/node_modules/my-pkg/package.json"
printf 'export const pkgBonus = 5n\n' > "$js_proj/extlib/node_modules/my-pkg/index.mjs"
printf '(library (name extlib) (js_externals ext.mjs my-pkg))\n' > "$js_proj/extlib/stag"
cat > "$js_proj/extlib/ext.mjs" <<'JS'
export const factor = 7n
let count = 0n
export function nextCount() { return ++count }
export function throwNullObj() { throw Object.create(null) }
export function throwUnicodeErr() { throw new Error('café') }
JS
cat > "$js_proj/extlib/use.stag" <<'STAG'
external factor : int = "factor" [@@js]
external pkg_bonus : int = "pkgBonus" [@@js]
external next_count : unit -> int = "nextCount" [@@js]
external throw_null_obj : unit -> unit = "throwNullObj" [@@js]
external throw_unicode_err : unit -> unit = "throwUnicodeErr" [@@js]
let scale x = Int.mul x factor
STAG
printf '(test (name suite) (libraries extlib))\n' > "$js_proj/tests/stag"
cat > "$js_proj/tests/state.stag" <<'STAG'
let mut n = 0
let init = print_string "A\000B\255"
let bump _ = n <- Int.add n 1; print_int n
STAG
cat > "$js_proj/tests/a.stag" <<'STAG'
let%expect_test "first" =
  State.bump (); [%expect {| 1 |}];
  print_int (Int.add (Extlib.Use.scale 6) Extlib.Use.pkg_bonus); [%expect {| 47 |}];
  print_int (Extlib.Use.next_count ()); [%expect {| 1 |}];
  print_int (Extlib.Use.next_count ()); [%expect {| 2 |}]
let%expect_test "second" =
  State.bump (); [%expect {| 2 |}];
  print_string "X\000Y\255"; [%expect "X\000Y\255"]
STAG
cat > "$js_proj/tests/b.stag" <<'STAG'
let%expect_test "isolated" =
  State.bump (); [%expect {| 1 |}];
  print_int (Extlib.Use.next_count ()); [%expect {| 1 |}]
STAG
printf '(test (name pure))\n' > "$js_proj/pure/stag"
cat > "$js_proj/pure/p.stag" <<'STAG'
let%expect_test "prerr_endline parity" =
  prerr_endline "on stderr";
  [%expect {| on stderr |}]
STAG

(
  cd "$js_proj"
  printf 'A\000B\377' > expected_setup
  # Invalid flag combinations exit 2
  for bad in "--js --jit" "--js -fuel 10" "--js -j 0" "--js -j -1" "--js --js" "--js -js" "-j 0" "--jobs=-1" "-j 2 --jobs=3"; do
    st=0
    # shellcheck disable=SC2086
    run_build test $bad suite >/dev/null 2>bad.err || st=$?
    test "$st" -eq 2
  done
  run_build test --interpreter -j 2 pure
  run_build test --jobs=2 -fuel 100000 pure

  # prerr_endline parity between interpreter and --js
  run_build test --interpreter pure
  run_build test --js pure
  # Sandboxed read_file parity between interpreter and --js
  cat > pure/p.stag <<'STAG'
let%expect_test "fs sandbox" =
  let _ = read_file "stag-project" in ()
STAG
  reject 'File I/O is not allowed during compile-time evaluation' test --interpreter pure
  reject 'File I/O is not allowed during compile-time evaluation' test --js pure

  # Cold and warm runs with --js (-j 1 verifies stateful js_externals isolation!) and -js -j 2
  run_build test --js suite > out_js1
  cmp expected_setup out_js1
  run_build test --js -j 1 suite > out_js1b
  cmp expected_setup out_js1b
  run_build test -js -j 2 suite > out_js2
  cmp expected_setup out_js2
  run_build test --jobs=2 --js suite > out_js3
  cmp expected_setup out_js3
  run_build test --js -j 16 suite > out_js4
  cmp expected_setup out_js4

  # Missing js_externals still fails even with warm cache
  mv extlib/ext.mjs extlib/ext.mjs.bak
  reject 'js-externals' test --js suite
  mv extlib/ext.mjs.bak extlib/ext.mjs

  # Expect mismatch + promote under --js
  cat >> tests/b.stag <<'STAG'
let%expect_test "correct" = print_int 123; [%expect {| 9 |}]
STAG
  reject 'expect-mismatch' test --js -j 2 suite
  grep -Fq '123' _stag/tests/b.stag.corrected
  cp err parallel.err
  cp _stag/tests/b.stag.corrected parallel.corrected
  reject 'expect-mismatch' test --js -j 1 suite
  cmp parallel.err err
  cmp parallel.corrected _stag/tests/b.stag.corrected
  run_build promote
  run_build test -js -j 2 suite > out_after_promote
  cmp expected_setup out_after_promote

  # Exceptions, local exceptions, unsafe shift bypass, exit, non-Error / Unicode JS throw, and compiled_only
  cat >> tests/a.stag <<'STAG'
exception E
let%expect_test "raises" = raise E
let%expect_test "raises local" =
  let module Local = struct exception Boom of int end in
  raise (Local.Boom 7)
let%expect_test "invalid shift bypasses handlers" =
  match Unsafe.Int.lsl 1 64 with
  | _ -> ()
  | exception _ -> ()
let%expect_test "exits" = exit 7
let%expect_test "null-proto throw" = Extlib.Use.throw_null_obj ()
let%expect_test "unicode err" = Extlib.Use.throw_unicode_err ()
let%expect_test "after" = State.bump (); [%expect {| 3 |}]
STAG
  reject 'Uncaught exception A.E' test --js -j 2 suite
  grep -Fq 'Uncaught exception A.Local.Boom' err
  grep -Fq 'Unsafe.Int.lsl: shift amount out of range 0..63' err
  grep -Fq 'Program exited with code 7' err
  grep -Fq 'Uncaught non-Error exception' err
  grep -Fq 'café' err
  grep -Fq '6 of 11 test(s) failed' err
  test ! -e _stag/tests/a.stag.corrected

  printf '(test (name suite) (libraries extlib) (compiled_only))\n' > tests/stag
  run_build test --interpreter suite | grep -Fq 'tests skipped (compiled_only)'
  reject 'Uncaught exception A.E' test --js suite

  # Initialisation failure
  printf 'exception Init\nlet main : unit = raise Init\n' > tests/a.stag
  echo 'let%expect_test "setup a" = ()' >> tests/a.stag
  reject 'Initialisation failed with Uncaught exception A.Init' test --js -j 2 suite
  for source in a b; do
    grep -Eq "^tests/$source.stag:[0-9]+:[0-9]+: note: While running this file$" err
  done
)
rm -rf "$js_proj"

# Splice fuel configuration: stag-project (splice_fuel N) and CLI --splice-fuel N precedence
fuel_proj="$(mktemp -d "${TMPDIR:-/tmp}/stag2_fuel_XXXXXX")"
trap 'rm -rf "$fuel_proj"' EXIT
mkdir -p "$fuel_proj/app"
printf '(splice_fuel 1000)\n' > "$fuel_proj/stag-project"
printf '(executable (name app))\n' > "$fuel_proj/app/stag"
cat > "$fuel_proj/app/main.stag" <<'STAG'
let spin n acc =
  match Int.le n 0 with
  | true -> acc
  | false -> spin (Int.sub n 1) (Int.add acc 1)

let value = .~(let v = spin 5000 0 in .< v >.)
let main = print_int value; print_endline ""
STAG
(
  cd "$fuel_proj"
  reject 'limit: 1000 steps' build
  grep -Fq 'Main.spin' err
  grep -Fq -- '--splice-fuel N' err
  # CLI --splice-fuel overrides stag-project
  run_build --splice-fuel 500000 exec app > out
  grep -Fxq '5000' out
  # Raising fuel via CLI preserves cached group (warm build with different --splice-fuel succeeds)
  run_build --splice-fuel=600000 build
  # Invalid --splice-fuel exits 2
  st=0
  run_build --splice-fuel 0 build >/dev/null 2>bad.err || st=$?
  test "$st" -eq 2
)
rm -rf "$fuel_proj"

# Cached AOT native test/bench/exec, c_sources header invalidation, uniform -j, auto mkdir -p
(
  aot_proj=$(mktemp -d)
  trap 'rm -rf "$aot_proj"' EXIT
  cd "$aot_proj"
  export STAG_CACHE=1 STAG_CACHE_DIR="$PWD/cache"
  touch stag-project
  mkdir -p clib suite app jsapp
  cat > clib/val.h <<'H'
#define C_VAL 100
H
  cat > clib/helper.c <<'C'
#include <stdint.h>
#include "val.h"
int64_t get_c_val(void) { return C_VAL; }
C
  echo '(library (name clib) (c_sources helper.c))' > clib/stag
  echo 'external get_c_val : unit -> int = "get_c_val" [@@noalloc]' > clib/api.stag

  echo '(test (name suite) (libraries clib) (compiled_only))' > suite/stag
  cat > suite/a.stag <<'STAG'
let%expect_test "c val" = print_int (Clib.Api.get_c_val ()); [%expect {| 100 |}]
let%bench "c bench" = Clib.Api.get_c_val ()
STAG

  echo '(executable (name app) (libraries clib))' > app/stag
  cat > app/main.stag <<'STAG'
let _ =
  match argv () with
  | ["exit"; code] -> exit (match Core.Int.of_string code with Some n -> n | None -> 1)
  | args -> print_int (Clib.Api.get_c_val ()); Core.List.iter (fun s -> print_string ":"; print_string s) args
STAG

  echo '(executable (name jsapp) (js_externals ext.mjs))' > jsapp/stag
  echo 'export const jsVal = 77n' > jsapp/ext.mjs
  cat > jsapp/main.stag <<'STAG'
external js_val : int = "jsVal" [@@js]
let _ =
  match argv () with
  | ["exit"; code] -> exit (match Core.Int.of_string code with Some n -> n | None -> 1)
  | args -> print_int js_val; Core.List.iter (fun s -> print_string ":"; print_string s) args
STAG

  # 1. Warm AOT test hits native/bin with 0 relink (same inode!)
  run_build build -j 2
  run_build test suite
  bins=("$STAG_CACHE_DIR"/native/bin/*/*)
  test "${#bins[@]}" -eq 1
  ln "${bins[0]}" cold-test-bin
  run_build test suite
  bins2=("$STAG_CACHE_DIR"/native/bin/*/*)
  test "${#bins2[@]}" -eq 1
  test "${bins2[0]}" -ef cold-test-bin

  # 2. Editing a C #include header invalidates the cached AOT binary!
  echo '#define C_VAL 200' > clib/val.h
  reject 'expect-mismatch' test suite
  grep -Fq '200' _stag/suite/a.stag.corrected
  run_build promote
  run_build test suite

  # 3. Cached AOT bench + bench --jit + bench -- -Ofoo
  run_build bench -j 2 'c bench' > bench-aot.out
  grep -Eq '^suite/c bench [0-9]+ ns/op' bench-aot.out
  run_build bench --jit -j 2 'c bench' > bench-jit.out
  grep -Eq '^suite/c bench [0-9]+ ns/op' bench-jit.out
  run_build bench -- -Ofoo > bench-dash.out
  test ! -s bench-dash.out

  # 4. Cached AOT exec + exit-code forwarding + exec --js + exec --jit + exec --interpreter + no temp-dir leak
  test "$(run_build exec -j 2 app -- hi there)" = "200:hi:there"
  test "$(run_build exec --jit -j 2 app -- hi)" = "200:hi"
  exec_tmp="$aot_proj/exec-tmp"
  mkdir -p "$exec_tmp"
  rc=0
  STAG_CACHE=0 TMPDIR="$exec_tmp" run_build exec app -- exit 19 || rc=$?
  test "$rc" -eq 19
  test -z "$(find "$exec_tmp" -mindepth 1 -maxdepth 1 -name 'stag-exec-*')"
  test "$(run_build exec --js -j 2 jsapp -- world)" = "77:world"
  rc=0
  TMPDIR="$exec_tmp" run_build exec --js jsapp -- exit 23 || rc=$?
  test "$rc" -eq 23
  test -z "$(find "$exec_tmp" -mindepth 1 -maxdepth 1 -name 'stag-exec-*')"
  rc=0
  run_build exec --js jsapp -- || rc=$?
  test "$rc" -eq 0

  # 5. Auto mkdir -p for -o on compile --target=native|js|llvm
  run_build compile --target=native -O0 --codegen-units=1 --lto=thin -o nested/nat/dir/app app
  test "$(./nested/nat/dir/app)" = 200
  run_build compile --target=llvm -o nested/ll/dir/app.ll app
  test -s nested/ll/dir/app.ll
  run_build compile --target=js -o nested/js/dir/jsapp.mjs jsapp
  test "$(node nested/js/dir/jsapp.mjs)" = 77
)

# Incremental .o cache hit-rate, -j determinism, ThinLTO cache determinism & read-only cache fallback.
(
  inc_proj=$(mktemp -d)
  trap 'chmod -R u+w "$inc_proj" 2>/dev/null || true; rm -rf "$inc_proj"' EXIT
  cd "$inc_proj"
  export STAG_CACHE=1 STAG_CACHE_DIR="$inc_proj/cache"
  touch stag-project
  mkdir -p lib app
  echo '(library (name lib))' > lib/stag
  # Generate 10 modules with non-trivial bodies so each hashes into distinct buckets.
  for i in 1 2 3 4 5 6 7 8 9 10; do
    cat > "lib/m${i}.stag" <<STAG
let compute_${i} x =
  let a = Int.add x $((i * 11)) in
  let b = Int.mul a $((i + 2)) in
  let c = Int.sub b $((i * 3)) in
  let d = Int.add c (Int.mul a 3) in
  Int.add d ${i}
STAG
  done
  echo '(executable (name app) (libraries lib))' > app/stag
  cat > app/main.stag <<'STAG'
let run x =
  let s1 = Lib.M1.compute_1 x in
  let s2 = Int.add s1 (Lib.M2.compute_2 s1) in
  let s3 = Int.add s2 (Lib.M3.compute_3 s2) in
  let s4 = Int.add s3 (Lib.M4.compute_4 s3) in
  let s5 = Int.add s4 (Lib.M5.compute_5 s4) in
  let s6 = Int.add s5 (Lib.M6.compute_6 s5) in
  let s7 = Int.add s6 (Lib.M7.compute_7 s6) in
  let s8 = Int.add s7 (Lib.M8.compute_8 s7) in
  let s9 = Int.add s8 (Lib.M9.compute_9 s8) in
  Int.add s9 (Lib.M10.compute_10 s9)

let _ = print_int (run 5)
STAG

  # 1. Cold -O2 --codegen-units=16 build populates native/obj/ and native/thinlto/ (when ThinLTO supported).
  run_build compile --target=native -O2 --codegen-units=16 -j 4 -o app-cold app
  out_before=$(./app-cold)
  obj_before=()
  while IFS= read -r f; do obj_before+=("$f"); done < <(find "$STAG_CACHE_DIR/native/obj" -name '*.o' | sort)
  n_before=${#obj_before[@]}
  echo "incremental .o cache cold count: $n_before"
  test "$n_before" -ge 8

  # Snapshot inodes of all cached .o files.
  mkdir -p snap
  idx=0
  for f in "${obj_before[@]}"; do
    ln "$f" "snap/o-$idx"
    idx=$((idx + 1))
  done

  # 2. Edit 1 function body in 1 module (lib/m5.stag) and rebuild.
  cat > lib/m5.stag <<'STAG'
let compute_5 x =
  let a = Int.add x 55 in
  let b = Int.mul a 7 in
  let c = Int.sub b 15 in
  let d = Int.add c (Int.mul a 3) in
  Int.add d 1005
STAG
  run_build compile --target=native -O2 --codegen-units=16 -j 4 -o app-warm app
  out_after=$(./app-warm)
  test "$out_before" != "$out_after"

  # Count total .o files in cache now: only 1-2 new .o files should have been added!
  obj_after=()
  while IFS= read -r f; do obj_after+=("$f"); done < <(find "$STAG_CACHE_DIR/native/obj" -name '*.o' | sort)
  n_after=${#obj_after[@]}
  new_objs=$((n_after - n_before))
  echo "incremental .o cache after 1-file edit: $n_before -> $n_after (+$new_objs new)"
  # Every original .o must still exist with the exact same inode (never overwritten).
  idx=0
  for f in "${obj_before[@]}"; do
    test "$f" -ef "snap/o-$idx"
    idx=$((idx + 1))
  done
  # At least 75% of units must hit cache (new_objs <= n_before / 4, at most 2 new .o's).
  test "$new_objs" -ge 1
  test "$new_objs" -le 2

  # 3. Determinism: -j 1 vs -j 4 (warm cache) vs STAG_CACHE=0 (cold, no .o/ThinLTO cache) must be byte-identical!
  run_build compile --target=native -O2 --codegen-units=16 -j 1 -o app-j1 app
  STAG_CACHE=0 run_build compile --target=native -O2 --codegen-units=16 -j 4 -o app-nocache app
  cmp app-warm app-j1
  cmp app-warm app-nocache

  # 4. Read-only cache directory fallback must still link cleanly (skipping ThinLTO cache dir & .o writes).
  chmod -R a-w "$STAG_CACHE_DIR"
  run_build compile --target=native -O2 --codegen-units=16 -j 2 -o app-ro app
  cmp app-warm app-ro
  chmod -R u+w "$STAG_CACHE_DIR"
)

echo 'Project discovery, checking, execution and JS compilation passed'
