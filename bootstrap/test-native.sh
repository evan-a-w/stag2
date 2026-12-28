#!/usr/bin/env bash
# Exercise the installed commands without a developer shell or host toolchain.
set -euo pipefail
bin=$(cd "$1" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
unset STAG2_JIT STAG2_CLANG STAG2_LD STAG2_LIBDIR STAG2_NODE STAG2_RUNTIME_A STAG2_RUNTIME_BC
touch stag-project
printf '(executable (name stag))\n' > stag
cp stag original
mkdir -p nested/child
ln -s nested/child link
printf 'let _ = print_int (Int.add 40 2)\n' > main.stag
printf '42' > expected
(
  export PATH=/no-system-tools
  "$bin/stag" run --jit main.stag > file-jit 2> diagnostics
  "$bin/stag" compile --target=native -o 'link/../file output' main.stag
  './nested/file output' > file-aot
  "$bin/stag-build" exec --jit stag > project-jit
  "$bin/stag-build" exec stag > project-exec-aot
  "$bin/stag-build" compile --target=llvm -o demo.ll stag
  "$bin/stag-build" compile --target=native stag
  ./_build/stag > project-aot
  "$bin/stag" compile --target=native -o new-nested/dir/auto-out main.stag
  ./new-nested/dir/auto-out > file-auto-mkdir
)
test ! -s diagnostics
cmp original stag
for output in file-jit file-aot project-jit project-exec-aot project-aot file-auto-mkdir; do
  cmp expected "$output"
done

cat > main.stag <<'EOF'
let line (_ : unit) =
  match read_line () with
  | Some bytes -> print_endline bytes
  | None -> print_endline "eof"

let main : unit =
  match argv () with
  | [src; dst; ""; "--jit"; "--"] ->
    let save = write_file dst in
    save "";
    (match read_file dst with "" -> () | _ -> exit 6);
    save (read_file src);
    (match read_file "missing" with
     | exception Sys_error _ -> ()
     | _ -> exit 2);
    (match write_file "original\000suffix" "" with
     | exception Sys_error _ -> ()
     | _ -> exit 3);
    (match write_file "nested" "" with
     | exception Sys_error _ -> ()
     | _ -> exit 4);
    line (); line (); line (); line ();
    prerr_endline "done";
    exit 17
  | ["line"] -> line (); line (); flush ()
  | ["char"] -> print_char 'x'; exit 0
  | ["flush"] -> print_string "buffer"; flush ()
  | ["stderr"] -> prerr_endline "error"; exit 0
  | ["invalid-exit"] ->
    (match exit 256 with
     | exception Sys_error _ -> exit 9
     | _ -> exit 8)
  | ["fifo"] ->
    (match write_file "fifo" (read_file "large") with
     | exception Sys_error msg -> prerr_endline msg
     | _ -> exit 9)
  | ["full"] ->
    (match write_file "/dev/full" "data" with
     | exception Sys_error msg -> print_endline msg
     | _ -> exit 8)
  | [] -> raise (Failure "missing arguments")
  | _ -> exit 5
EOF
printf 'a\000\377\r\n\nlast' > stdin
printf 'a\000\377\n\nlast\neof\n' > expected
printf 'done\n' > expected-err
printf 'prefix\000\377%020000d' 1 > 'in é'
check_guest() {
  local status=0
  printf 'stale' > copy
  PATH=/no-system-tools "$@" 'in é' copy '' --jit -- < stdin > actual 2> diagnostics || status=$?
  test "$status" = 17 || { cat diagnostics >&2; return 1; }
  cmp expected actual
  cmp expected-err diagnostics
  cmp 'in é' copy
  cmp original stag
}
check_guest "$bin/stag" run --jit main.stag --
check_guest "$bin/stag-build" exec --jit stag --
PATH=/no-system-tools "$bin/stag" compile --target=native -o single main.stag
check_guest ./single
PATH=/no-system-tools "$bin/stag-build" compile --target=native stag
check_guest ./_build/stag

# Reuse the same cached module with new arguments, an exact block and a
# line larger than the host's initial buffer.
printf '%08192d' 1 > 'in é'
check_guest "$bin/stag-build" exec --jit stag --
printf '%020000d\r\n' 7 > stdin
printf '%020000d\neof\n' 7 > expected
PATH=/no-system-tools "$bin/stag-build" exec --jit stag -- line < stdin > actual
cmp expected actual
./single line < stdin > actual
cmp expected actual

# The reader disconnects during a write larger than the pipe capacity.
# pipefail also checks that SIGPIPE did not terminate the guest.
mkfifo fifo
printf '%02097152d' 1 > large
check_fifo() {
  timeout 120 bash -o pipefail -c '"$@" fifo 2>diagnostics | head -c 1 fifo > first' _ "$@"
  test -s first
  grep -Fq 'fifo: ' diagnostics
}
check_fifo ./single
check_fifo "$bin/stag-build" exec --jit stag --

if test -c /dev/full; then
  check_full() {
    local status arg
    for arg in char flush; do
      status=0
      "$@" "$arg" >/dev/full 2>diagnostics || status=$?
      test "$status" = 1
      test -s diagnostics
    done
    for arg in stderr invalid-exit; do
      status=0
      "$@" "$arg" 2>/dev/full || status=$?
      test "$status" = 1
    done
    "$@" full > diagnostics
    grep -Fq '/dev/full: ' diagnostics
  }
  check_full ./single
  check_full "$bin/stag-build" exec --jit stag --
fi

printf 'missing arguments\n' > expected-err
status=0
PATH=/no-system-tools "$bin/stag-build" exec --jit stag 2> diagnostics || status=$?
test "$status" = 1
cmp expected-err diagnostics
