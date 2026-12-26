#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/../../.."
source bootstrap/native-tools.sh

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Check the batch worker can host nested live execution using its own runtime
# and stdout stack, without loading another copy of the runtime archive.
cat > "$work/worker.c" <<'C'
#include "host.h"
#include "stag_rt.h"
#include "stag_orc.h"
#include <string.h>

static void capture(void *ctx, const unsigned char *bytes, size_t size) {
  if (size == 1 && bytes[0] == 'x') ++*(int *)ctx;
}

int main(int argc, char **argv) {
  int captured = 0;
  stag_host_output_sink_t sink;
  stag_host_push_output_sink(&sink, capture, &captured);
  if (stag_host_current_output_sink()) return 1;
  stag_rt_t *rt = stag_rt_init();
  if (!rt || stag_host_current_output_sink()) return 2;
  stag_host_push_output_sink(&sink, capture, &captured);
  size_t count = 0;
  const stag_rt_symbol_t *symbols = stag_rt_exported_symbols(&count);
  stag_rt_symbol_t output = {"stag_output", (void (*)(void))stag_output};
  char *err = NULL;
  stag_orc_t *orc = stag_orc_create_with_symbols(0, symbols, count, &output, 1, &err);
  const char ir[] =
    "declare ptr @stag_rt_current()\n"
    "declare i32 @stag_output(i32, ptr, i64, i32)\n"
    "define ptr @nested(ptr %msg) {\n"
    "  call i32 @stag_output(i32 1, ptr %msg, i64 1, i32 0)\n"
    "  %rt = call ptr @stag_rt_current()\n"
    "  ret ptr %rt\n}\n";
  if (!orc || stag_orc_load_ir(orc, "guest", ir, strlen(ir), &err)) return 3;
  typedef stag_rt_t *(*guest_fn)(const char *);
  guest_fn nested = (guest_fn)stag_orc_lookup(orc, "guest", "nested", &err);
  if (!nested || nested("x") != rt || captured != 1) return 4;
  if (stag_host_current_output_sink() != &sink) return 5;
  stag_host_pop_output_sink(&sink);
  if (stag_host_current_output_sink()) return 6;
  stag_host_restore_output_sink(&sink);
  stag_rt_destroy(rt);
  stag_orc_destroy(orc);
  return stag_host_current_output_sink() != NULL;
}
C
"$STAG2_CLANG" -Ibackends/native/jit -Ibackends/native/runtime -Ibackends/native/include \
  -S -emit-llvm "$work/worker.c" -o "$work/worker.ll"
orc="$work/libstag_orc.so"
if [[ $(uname -s) == Darwin ]]; then orc="$work/libstag_orc.dylib"; fi
bash backends/native/jit/build-orc.sh "$orc"
worker=("$STAG2_JIT" --quiet --library "$orc")
"${worker[@]}" --runtime-bitcode "$STAG2_RUNTIME_BC" "$work/worker.ll" "$work/worker.ll"
# JITLink cannot load native ELF TLS relocations (TLSLD/TLSDESC).
# Exercise the positional archive loader with the same runtime compiled
# for JIT TLS, leaving the production AOT archive on native TLS.
"$STAG2_CLANG" -fPIC -femulated-tls -c "$STAG2_RUNTIME_BC" -o "$work/runtime.o"
llvm-ar rcs "$work/runtime.a" "$work/runtime.o"
"${worker[@]}" "$work/runtime.a" "$work/worker.ll" "$work/worker.ll"
"$STAG2_JIT" --exec --library "$orc" --archive "$work/runtime.a" "$work/worker.ll"

cat > "$work/mod_a.stag" <<'STAG'
exception Alpha of exn

let make_adder n = fun x -> Int.add n x
let mut state = "init_a"
let mut fn_cell = make_adder 10

let make_dyn n =
  let module LocalA = struct
    exception DynA of int
    let check e = match e with DynA k -> k | _ -> -1
    let make v = DynA v
  end in
  (LocalA.make n, LocalA.check)

let check msg ok = match ok with true -> () | false -> raise (Failure msg)

let _ : unit =
  check "a closure" (Int.equal (fn_cell 5) 15);
  state <- String.append state ":updated";
  fn_cell <- make_adder 20;
  check "a state" (String.equal state "init_a:updated");
  check "a closure2" (Int.equal (fn_cell 22) 42);
  let p1 = make_dyn 11 in
  let p2 = make_dyn 22 in
  let inner =
    match p1, p2 with
    | (e1, c1), (e2, c2) ->
      check "a dyn self1" (Int.equal (c1 e1) 11);
      check "a dyn cross1" (Int.equal (c1 e2) (-1));
      check "a dyn self2" (Int.equal (c2 e2) 22);
      check "a dyn cross2" (Int.equal (c2 e1) (-1));
      e1
  in
  let caught =
    match raise (Alpha inner) with
    | _ -> false
    | exception Alpha _ -> true
  in
  check "a static exn" caught;
  match make_dyn 101 with
  | e, _ -> raise (Alpha e)
STAG

cat > "$work/mod_b.stag" <<'STAG'
exception Beta of exn

let make_mul n = fun x -> Int.mul n x
let mut log = "init_b"
let mut op = make_mul 3

let make_dyn n =
  let module LocalB = struct
    exception DynB of int
    let check e = match e with DynB k -> k | _ -> -1
    let make v = DynB v
  end in
  (LocalB.make n, LocalB.check)

let check msg ok = match ok with true -> () | false -> raise (Failure msg)

let _ : unit =
  check "b closure" (Int.equal (op 7) 21);
  log <- String.append log ":updated";
  op <- make_mul 6;
  check "b log" (String.equal log "init_b:updated");
  check "b closure2" (Int.equal (op 7) 42);
  let p1 = make_dyn 44 in
  let p2 = make_dyn 55 in
  let inner =
    match p1, p2 with
    | (e1, c1), (e2, c2) ->
      check "b dyn self1" (Int.equal (c1 e1) 44);
      check "b dyn cross1" (Int.equal (c1 e2) (-1));
      check "b dyn self2" (Int.equal (c2 e2) 55);
      check "b dyn cross2" (Int.equal (c2 e1) (-1));
      e1
  in
  let caught =
    match raise (Beta inner) with
    | _ -> false
    | exception Beta _ -> true
  in
  check "b static exn" caught;
  match make_dyn 202 with
  | e, _ -> raise (Beta e)
STAG

cat > "$work/mod_c.stag" <<'STAG'
exception Gamma of int

let mut acc = "start"
let make_step k = fun x -> Int.add x k
let mut step = make_step 10

let check msg ok = match ok with true -> () | false -> raise (Failure msg)

let _ : unit =
  acc <- String.append acc ":ok";
  step <- make_step 32;
  check "c acc" (String.equal acc "start:ok");
  check "c step" (Int.equal (step 10) 42);
  let module LocalC = struct
    exception DynC of int
  end in
  let v =
    match raise (Gamma 9) with
    | _ -> 0
    | exception Gamma n ->
      match raise (LocalC.DynC (Int.add n 1)) with
      | _ -> 0
      | exception LocalC.DynC m -> m
  in
  check "c exn" (Int.equal v 10)
STAG

stag_tool "$STAG2_BUILD" compile --target=js -o "$work/gen.mjs" native_mono_gen
bootstrap/node "$work/gen.mjs" --module-plain mod_a "$work/mod_a.stag" "$work/mod_a.plain.ll"
bootstrap/node "$work/gen.mjs" --module-plain mod_b "$work/mod_b.stag" "$work/mod_b.plain.ll"
bootstrap/node "$work/gen.mjs" --module-plain mod_c "$work/mod_c.stag" "$work/mod_c.plain.ll"
bootstrap/node "$work/gen.mjs" --module mod_a "$work/mod_a.stag" "$work/mod_a.opt.ll"
bootstrap/node "$work/gen.mjs" --module mod_b "$work/mod_b.stag" "$work/mod_b.opt.ll"
bootstrap/node "$work/gen.mjs" --module mod_c "$work/mod_c.stag" "$work/mod_c.opt.ll"

"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -O2 -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/jit \
  -c backends/native/jit/test_orc.c -o "$work/test_orc.o"
"${CXX:-clang++}" $(llvm-config --cxxflags) -isystem "$(llvm-config --includedir)" -std=c++17 -Wall -Wextra -Werror -O2 \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/jit \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.o"
"${CXX:-clang++}" -O2 -pthread "$work/test_orc.o" "$work/stag_orc.o" "$STAG2_RUNTIME_A" \
  -o "$work/test_orc" \
  $(llvm-config --ldflags --libs orcjit native irreader passes --system-libs)

# Mechanical completeness check: stag_rt_exported_symbols() must match all
# public stag_rt_*/stag_str_* declarations in stag_rt.h + stag_ffi.h, and every
# externally-defined stag_rt_*/stag_str_* symbol in stag_rt.bc must be either
# exported in stag_rt_symbols.c or declared in the internal runtime or symbol table headers.
"$work/test_orc" --list-rt-symbols | sort > "$work/exported_syms.txt"
test "$(wc -l < "$work/exported_syms.txt")" -eq "$(sort -u "$work/exported_syms.txt" | wc -l)"
extract_header_syms() {
  "${CC:-clang}" -E -P -Ibackends/native/include -Ibackends/native/runtime "$@" \
    | grep -oE '(^|[^a-zA-Z0-9_])stag_(rt|str)_[a-zA-Z0-9_]+[[:space:]]*\(' \
    | sed 's/^[^a-zA-Z0-9_]//; s/[[:space:]]*($//' | sort -u
}
{
  extract_header_syms backends/native/runtime/stag_rt.h
  extract_header_syms backends/native/include/stag_ffi.h
} | sort -u > "$work/public_header_syms.txt"
diff -u "$work/public_header_syms.txt" "$work/exported_syms.txt"

extract_header_syms backends/native/runtime/stag_rt_internal.h backends/native/runtime/stag_rt_symbols.h > "$work/internal_header_syms.txt"
llvm-nm --defined-only --extern-only -j "$STAG2_RUNTIME_BC" \
  | grep -E '^stag_(rt|str)_' | sort -u > "$work/bc_syms.txt"
comm -23 "$work/bc_syms.txt" "$work/exported_syms.txt" > "$work/bc_unexported.txt"
unexpected=$(comm -23 "$work/bc_unexported.txt" "$work/internal_header_syms.txt")
if [ -n "$unexpected" ]; then
  echo "Unexported runtime symbols missing from stag_rt_symbols.c and stag_rt_internal.h:" >&2
  echo "$unexpected" >&2
  exit 1
fi
echo "Runtime symbol table completeness check passed!"

for mode in plain opt; do
  for debug in 0 1; do
    echo "Running test_orc ($mode, STAG_GC_DEBUG=$debug)"
    STAG_GC_DEBUG=$debug "$work/test_orc" "$work/mod_a.$mode.ll" "$work/mod_b.$mode.ll" "$work/mod_c.$mode.ll"
  done
done

# Also verify under AddressSanitizer + UndefinedBehaviorSanitizer (catches OOB reads
# on non-NUL-terminated IR buffers in stag_orc_load_ir).
"${CC:-clang}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/jit \
  -c backends/native/jit/test_orc.c -o "$work/test_orc.asan.o"
"${CXX:-clang++}" $(llvm-config --cxxflags) -isystem "$(llvm-config --includedir)" -std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/jit \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.asan.o"
"${CXX:-clang++}" -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  "$work/test_orc.asan.o" "$work/stag_orc.asan.o" "$STAG2_RUNTIME_A" \
  -o "$work/test_orc_asan" \
  $(llvm-config --ldflags --libs orcjit native irreader passes --system-libs)
for debug in 0 1; do
  echo "Running test_orc ASan+UBSan (opt, STAG_GC_DEBUG=$debug)"
  ASAN_OPTIONS=detect_leaks=0 STAG_GC_DEBUG=$debug "$work/test_orc_asan" "$work/mod_a.opt.ll" "$work/mod_b.opt.ll" "$work/mod_c.opt.ll"
done
echo "All multi-module ORC integration checks passed!"
