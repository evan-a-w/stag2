#!/usr/bin/env bash
set -euo pipefail
tool=$1
host=$(cd "$(dirname "$0")/../.." && pwd)/bootstrap/node
mkdir "$2"
cd "$2"
touch stag-project
mkdir bin
echo '(executable (name hello))' > bin/stag
printf '%s\n' 'let main = print_string "A\000B\255"' > bin/main.stag
"$host" "$tool" exec hello > reference
"$host" "$tool" exec --jit hello > native
cmp reference native
# Follow a back edge through a sealed peer in the native executable.
echo 'let f n = match Int.equal n 0 with true -> 7 | false -> B.g (Int.sub n 1)' > bin/a.stag
echo 'val f : int -> int' > bin/a.stagi
echo 'let g n = match Int.equal n 0 with true -> 8 | false -> A.f (Int.sub n 1)' > bin/b.stag
echo 'let main = print_int (A.f 5)' > bin/main.stag
printf '8' > reference
"$host" "$tool" exec --jit hello > native
cmp reference native
echo '(test (name demo))' > stag
cat > state.stag <<'EOF'
let mut n = 0
let init = print_endline "setup"
let bump _ = n <- Int.add n 1; print_int n
EOF
cat > a.stag <<'EOF'
let%expect_test "first" =
  State.bump (); [%expect {| 1 |}];
  print_int 42; [%expect {| 42 |}]
let%expect_test "second" = State.bump (); [%expect {| 2 |}]
EOF
cat > b.stag <<'EOF'
let%expect_test "isolated" = State.bump (); [%expect {| 1 |}]
EOF
echo setup > expected
run_tests() {
  "$host" "$tool" test --jit demo demo > actual
  cmp expected actual
}
run_tests
cat >> b.stag <<'EOF'
let%expect_test "correct" = print_int 123; [%expect {| 9 |}]
EOF
reject() {
  local status=0
  "$host" "$tool" test --jit demo > actual 2>err || status=$?
  test "$status" = 1
  grep -F "$1" err
}
reject expect-mismatch
grep -F 123 _stag/b.stag.corrected
"$host" "$tool" promote
run_tests
cat >> a.stag <<'EOF'
exception E
let%expect_test "raises" = raise E
let%expect_test "raises local" =
  let module Local = struct exception Boom of int end in
  raise (Local.Boom 7)
let%expect_test "after" = State.bump (); [%expect {| 3 |}]
EOF
reject 'Uncaught exception A.E'
grep -F 'Uncaught exception A.Local.Boom' err
grep -F '2 of 7 test(s) failed' err
test ! -e _stag/a.stag.corrected
echo '(test (name demo) (compiled_only))' > stag
"$host" "$tool" test demo | grep -F 'tests skipped'
reject 'Uncaught exception A.E'
grep -F 'Uncaught exception A.Local.Boom' err
cat > bin/main.stag <<'EOF'
let main : unit =
  let module Local = struct exception Boom of int end in
  raise (Local.Boom 7)
EOF
status_interp=0
"$host" "$tool" exec hello > /dev/null 2> interp.err || status_interp=$?
test "$status_interp" = 1
status_jit=0
"$host" "$tool" exec --jit hello > /dev/null 2> jit.err || status_jit=$?
test "$status_jit" = 1
grep -Fq 'Uncaught exception Main.Local.Boom' interp.err
grep -Fq 'Uncaught exception Main.Local.Boom' jit.err
cmp interp.err jit.err
cat > a.stag <<'EOF'
let%expect_test "invalid shift bypasses handlers" =
  match Unsafe.Int.lsl 1 64 with
  | _ -> ()
  | exception _ -> ()
let%expect_test "zero divisor" = print_int (Unsafe.Int.urem 1 0)
let%expect_test "signed overflow" =
  print_int (Unsafe.Int.sdiv (-9223372036854775808) (-1))
let%expect_test "after" = print_int (Unsafe.Int.lsl 1 3); [%expect {| 8 |}]
EOF
reject 'Unsafe.Int.lsl: shift amount out of range 0..63'
grep -Fq 'Unsafe.Int.urem: division by zero' err
grep -Fq 'Unsafe.Int.sdiv: signed division overflow' err
grep -Fq '3 of 6 test(s) failed' err
echo 'exception Init let main : unit = raise Init' > a.stag
reject 'Initialisation failed with Uncaught exception'
echo 'JIT setup, isolation, checkpoints, promotion and exception recovery passed'
