#!/usr/bin/env bash
# Pass the project driver command, including its launcher if necessary.
set -euo pipefail
repo_root=$(pwd)
if [[ -z ${STAG2_LIBDIR:-} ]]; then export STAG2_LIBDIR="$repo_root"; fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
touch stag-project
mkdir -p lib/native app suite libs nixlibs
if [[ -n ${STAG2_JIT:-} ]]; then
  if "$STAG2_JIT" --exec --unknown dummy.ll 2>bad-cli; then exit 1; fi
  grep -q 'usage: stag-jit' bad-cli
  echo keep > events
  if "$STAG2_JIT" --events events --no-runtime dummy.ll 2>bad-cli; then exit 1; fi
  grep -qx keep events
  cat > close.ll <<'EOF'
declare i32 @close(i32)
define i32 @main(i32 %argc, ptr %argv) {
  %status = call i32 @close(i32 1)
  ret i32 %status
}
EOF
  if "$STAG2_JIT" --offsets --events events --no-runtime close.ll >out 2>bad-offset; then exit 1; fi
  grep -qF 'close.ll: cannot read guest stdout offset' bad-offset
fi
ln -s absent unrelated.c
# Use host tools only to prepare fixtures. A packaged driver must supply
# its own compiler and worker with no system tools on PATH.
packaged=false
if [[ $1 == --packaged ]]; then packaged=true; shift; fi
driver() {
  if "$packaged"; then
    (unset STAG2_JIT STAG2_CLANG STAG2_LD STAG2_LIBDIR STAG2_NODE STAG2_RUNTIME_A STAG2_RUNTIME_BC; export PATH=/no-system-tools; "$@")
  else
    "$@"
  fi
}
echo 'int foreign_static(void) { return 12; }' > libs/static.c
echo 'int foreign_shared(void) { return 13; } int precedence(void) { return 1; }' > libs/shared.c
echo 'int precedence(void) { return 2; }' > libs/second.c
echo 'int from_nix(void) { return 3; }' > nixlibs/nix.c
echo 'int low(void) { return 4; }' > libs/low.c
echo 'extern int low(void); int high(void) { return low(); }' > libs/high.c
clang -fPIC -c libs/second.c -o libs/second.o
ar rcs libs/libstagfixture_second.a libs/second.o
clang -fPIC -c libs/static.c -o libs/static.o
mkdir 'static libs'
ar rcs 'static libs/libstagfixture_static.a' libs/static.o
if [[ $(uname) = Darwin ]]; then
  clang -dynamiclib libs/shared.c -o "$PWD/libs/libstagfixture_shared.dylib"
  clang -dynamiclib nixlibs/nix.c -o "$PWD/nixlibs/libstagfixture_nix.dylib"
  clang -dynamiclib libs/low.c -install_name @rpath/libstagfixture_low.dylib -o libs/libstagfixture_low.dylib
  clang -dynamiclib libs/high.c -Llibs -lstagfixture_low -o "$PWD/libs/libstagfixture_high.dylib"
else
  clang -fPIC -shared libs/shared.c -o libs/libstagfixture_shared.so
  clang -fPIC -shared nixlibs/nix.c -o nixlibs/libstagfixture_nix.so
  clang -fPIC -shared libs/low.c -o libs/libstagfixture_low.so
  NIX_DONT_SET_RPATH=1 NIX_LDFLAGS="" clang -fPIC -shared libs/high.c -Llibs -lstagfixture_low -o libs/libstagfixture_high.so
  readelf -d libs/libstagfixture_high.so > dynamic
  grep -q 'NEEDED.*libstagfixture_low.so' dynamic
  if grep -E '(RPATH|RUNPATH)' dynamic; then exit 1; fi
fi
export NIX_LDFLAGS="-L$PWD/nixlibs ${NIX_LDFLAGS:-}"
export NIX_CFLAGS_COMPILE="-Wpedantic -Werror ${NIX_CFLAGS_COMPILE:-}"
export LIBRARY_PATH="$PWD/static libs:$PWD/libs${LIBRARY_PATH:+:$LIBRARY_PATH}"
cat > lib/stag <<'EOF'
(library (name ffi) (c_sources base.c)
  (select api
    ((native posix) (implementation native/api.stag)
      (c_sources native/ffi.c) (c_libraries stagfixture_shared stagfixture_second stagfixture_static stagfixture_nix stagfixture_high m))
    ((js) (implementation js/api.stag) (c_sources absent.c))))
EOF
echo 'val run : unit -> unit' > lib/api.stagi
echo 'long offset(void) { return 2; }' > lib/base.c
cat > lib/native/ffi.c <<'EOF'
#include <stag_ffi.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
extern long offset(void);
#include <stdio.h>
extern int foreign_static(void);
extern int foreign_shared(void);
extern int high(void), from_nix(void), precedence(void);
static int token;
__attribute__((constructor)) static void init(void) { token = foreign_static() + foreign_shared(); }
__attribute__((destructor)) static void finish(void) { fputs("finished\n", stderr); }
uint8_t compare(uint8_t x) { return x + 1; }
uint8_t body(uint8_t *v) {
  if (token != 25 || high() != 4 || from_nix() != 3 || precedence() != 1) abort();
  fputs("checkpoint 999 999\n", stderr);
  *v = 2;
  return 2;
}
uint8_t alias(int32_t *a, int32_t *b) {
  (*a)++;
  (*b)++;
  return a == b;
}
void set_both(int32_t *a, int32_t *b) {
  if (a == b || *a != 10 || *b != 10) abort();
  *a = 100;
  *b = 200;
}
void mixed(int32_t *a, void **b) {
  if ((void *)a == (void *)b || *a != 42 || (uintptr_t)*b != 42) abort();
  *a = 17;
  *b = (void *)(uintptr_t)23;
}
void mixed_reverse(void **a, int32_t *b, void **again) {
  if (a != again || (void *)a == (void *)b || (uintptr_t)*a != 23 || *b != 23) abort();
  *a = (void *)(uintptr_t)7;
  *b = 42;
}
void *open_handle(void) { return &token; }
uint8_t valid(void *h) { return h == &token; }
uint8_t invert(uint8_t b) { return !b; }
uint8_t letter(uint8_t c) { return c + 1; }
int64_t sum(int64_t a, int64_t b) { return a + b + offset(); }
#define ID(name, type) type name(type x) { return x; }
ID(id8, int8_t)
ID(id16, int16_t)
ID(id32, int32_t)
ID(id64, int64_t)
ID(uid8, uint8_t)
ID(uid16, uint16_t)
ID(uid32, uint32_t)
ID(uid64, uint64_t)
float twice(float x) { return 2*x; }
double root(double x) { return sqrt(x); }
stag_str_t clone_bytes(stag_str_t s) {
  return stag_str_new(stag_str_data(s), stag_str_len(s));
}
void update(int32_t *i, double *d, stag_str_t *s, void **h) {
  if (stag_str_len(*s) != 3 || memcmp(stag_str_data(*s), "a\0b", 3)) abort();
  *i -= 3;
  *d *= -2;
  *s = stag_str_new(NULL, 0);
  if (!stag_str_data(*s) || *h != &token) abort();
  *h = NULL;
}
EOF
cat > lib/native/api.stag <<'EOF'
type handle
type leaf = {x : i32; y : i32}
type tree = {left : leaf; right : leaf}
module M : sig type t val hide : ptr[i32] -> ptr[t] end = struct
  type t = i32
  let hide (p : ptr[i32]) = p
end
external mixed : ptr[i32] -> ptr[M.t] -> unit = "mixed"
external mixed_reverse : ptr[M.t] -> ptr[i32] -> ptr[M.t] -> unit = "mixed_reverse"
external set_both : ptr[i32] -> ptr[i32] -> unit = "set_both"
type values = {number : i32; real : f64}
external wrap : u8 -> u8 = "compare"
external noncanonical : ptr[bool] -> bool = "body"
external alias : ptr[i32] -> ptr[i32] -> bool = "alias"
external open_handle : unit -> handle = "open_handle"
external valid : handle -> bool = "valid"
external invert : bool -> bool = "invert"
external letter : char -> char = "letter"
external sum : int -> int -> int = "sum"
external signed8 : i8 -> i8 = "id8"
external signed16 : i16 -> i16 = "id16"
external signed32 : i32 -> i32 = "id32"
external signed64 : i64 -> i64 = "id64"
external unsigned8 : u8 -> u8 = "uid8"
external unsigned16 : u16 -> u16 = "uid16"
external unsigned32 : u32 -> u32 = "uid32"
external unsigned64 : u64 -> u64 = "uid64"
external twice : f32 -> f32 = "twice"
external root : f64 -> f64 = "root"
external clone : string -> string = "clone_bytes"
external update : ptr[i32] -> ptr[f64] -> ptr[string] -> ptr[handle] -> unit = "update"
let check b = match b with true -> () | false -> raise (Failure "C ABI")
let apply f x = f x
let run (_ : unit) =
  check (U8.equal (wrap 255u8) 0u8);
  let flag = Ptr.make false in
  check (Bool.equal (noncanonical flag) true);
  check (Bool.equal flag.* true);
  let p = Ptr.make 40i32 in
  check (alias p p);
  check (I32.equal p.* 42i32);
  mixed p (M.hide p);
  check (I32.equal p.* 23i32);
  mixed_reverse (M.hide p) p (M.hide p);
  check (I32.equal p.* 42i32);
  let sub = {x = 10i32; y = 20i32} in
  let r1 = Ptr.make sub in
  let r2 = Ptr.make sub in
  set_both (Ptr.at r1 (.x)) (Ptr.at r2 (.x));
  check (I32.equal r1.*.x 100i32);
  check (I32.equal r2.*.x 200i32);
  let r = Ptr.make {left = sub; right = sub} in
  set_both (Ptr.at r (.left.x)) (Ptr.at r (.right.x));
  check (I32.equal r.*.left.x 100i32);
  check (I32.equal r.*.right.x 200i32);
  check (I32.equal sub.x 10i32);
  check (Int.equal (I8.to_int (signed8 (-128i8))) (-128));
  check (Int.equal (I16.to_int (signed16 (-32768i16))) (-32768));
  check (Int.equal (I32.to_int (signed32 (-2147483648i32))) (-2147483648));
  check (I64.equal (signed64 (-5000000000i64)) (-5000000000i64));
  check (Int.equal (U8.to_int (unsigned8 255u8)) 255);
  check (Int.equal (U16.to_int (unsigned16 65535u16)) 65535);
  check (Int.equal (U32.to_int (unsigned32 4294967295u32)) 4294967295);
  check (U64.equal (unsigned64 18446744073709551615u64) 18446744073709551615u64);
  check (F32.equal (twice (-1.25f32)) (-2.5f32));
  check (F64.equal (root 6.25) 2.5);
  check (invert false);
  check (Char.equal (letter 'a') 'b');
  let pair = Ptr.make {number = -4i32; real = 1.25} in
  let i = Ptr.at pair (.number) in
  let d = Ptr.at pair (.real) in
  let s = Ptr.make (clone "a\000b") in
  let h = Ptr.make (open_handle ()) in
  check (valid h.*);
  update i d s h;
  check (I32.equal i.* (-7i32));
  check (F64.equal d.* (-2.5));
  check (alias i (Ptr.at pair (.number)));
  check (I32.equal i.* (-5i32));
  check (String.equal s.* "");
  check (invert (valid h.*));
  let add = apply sum 30 in
  print_int (apply add 10)
EOF
echo '(executable (name app) (libraries ffi))' > app/stag
echo 'let main = Ffi.Api.run ()' > app/main.stag
echo '(test (name suite) (libraries ffi))' > suite/stag
echo 'let%expect_test "C" = Ffi.Api.run (); [%expect {| 42 |}]' > suite/test.stag
driver "$@" compile --target=native -o run app
test "$(./run 2>aot.err)" = 42 || { cat aot.err; exit 1; }
grep -q finished aot.err
test "$(driver "$@" exec --jit app 2>jit.err)" = 42 || { cat jit.err; exit 1; }
grep -q finished jit.err || { cat jit.err; exit 1; }
driver "$@" test --jit suite 2>suite.err || { cat suite.err; exit 1; }
grep -q 'checkpoint 999 999' suite.err
(
  export STAG_CACHE_DIR="$PWD/levels" STAG_CACHE=1
  for level in -O0 -O2; do
    driver "$@" compile --target=native -j 2 "$level" -o run app
    test "$(./run)" = 42
    test "$(driver "$@" exec --jit "$level" app)" = 42
    driver "$@" test --jit "$level" suite
    find levels/native -name '*.bc' | sort > "$level.bc"
    find levels/native \( -name '*.so' -o -name '*.dylib' \) | sort > "$level.shared"
  done
  test -s ./-O0.bc
  test -s ./-O0.shared
  test "$(wc -l < ./-O2.bc)" -eq "$((2 * $(wc -l < ./-O0.bc)))"
  cmp ./-O0.shared ./-O2.shared
)
mkdir guest
echo '(executable (name guest))' >guest/stag
echo 'let _ = Core.List.iter print_endline (argv ())' >guest/main.stag
test "$(driver "$@" exec --jit -O2 guest -- -O4)" = -O4
driver "$@" compile --target=llvm -o guest.ll guest
test -s guest.ll
driver "$@" bench -- -Ofoo
for flags in 'compile --target=js --fast-build app' 'compile --target=native --fast-build --codegen-units 2 app' 'compile --target=native --fast-build --fast-build app' 'compile --target=native --codegen-units 0 app' 'compile --target=js --codegen-units 2 app' 'compile --target=native --lto=full app' 'compile --target=native --lto full app' 'compile --target=native --lto=none --lto=thin app' 'compile -j 0 --target=native app' 'compile -j 2 --jobs=3 --target=native app' 'compile --target=llvm -O2 guest' 'compile --target -O2 native app' '-O2 exec --jit app' 'compile --target=browser -O2 guest' 'test --js -O2 suite' 'test --jit -O4' 'exec --jit -O4 app' 'compile -O4 --target=native app' 'test --interpreter -O1' 'exec --interpreter -O0 app' 'exec --js -O0 app' 'bench --interpreter -O2' 'bench -Ofoo' 'test --jit --lto=thin suite' 'test --jit --codegen-units 2 suite' 'exec --jit --fast-build app' 'build -O2' 'build --lto=thin' 'compile --target=js -O3 app'; do
  status=0
  driver "$@" $flags 2>err || status=$?
  test "$status" = 2
  grep -q 'usage: stag2_build' err
done
test "$(STAG_CACHE_DIR="$PWD/app/stag" driver "$@" exec --jit app)" = 42
echo 'long offset(void) { return 3; }' > lib/base.c
test "$(driver "$@" exec --jit app)" = 43
driver "$@" compile --target=native -o run app
test "$(./run)" = 43

mkdir conflict
echo '(test (name conflict))' > conflict/stag
cat > conflict/test.stag <<'EOF'
external first : int -> int = "same_symbol"
external second : int -> bool = "same_symbol"
let%expect_test "conflict" =
  print_int (first 1);
  print_int (match second 2 with true -> 1 | false -> 0)
EOF
if driver "$@" test --jit conflict 2>diagnostics; then exit 1; fi
cat diagnostics
grep -Eq '^conflict/test.stag:5:[0-9]+: conflicting-c-symbol:' diagnostics
grep -Eq '^conflict/test.stag:4:[0-9]+: note: First declaration used here' diagnostics
if grep -F 'test-backend:' diagnostics; then exit 1; fi

cat > conflict/test.stag <<'EOF'
external first : int -> int = "same_noalloc" [@@noalloc]
external second : int -> int = "same_noalloc"
let%expect_test "conflict-noalloc" =
  print_int (first 1);
  print_int (second 2)
EOF
if driver "$@" test --jit conflict 2>diagnostics; then exit 1; fi
cat diagnostics
grep -Eq '^conflict/test.stag:5:[0-9]+: conflicting-c-symbol:' diagnostics
grep -Eq '^conflict/test.stag:4:[0-9]+: note: First declaration used here' diagnostics

mkdir inline_lib inline_app
cat > inline_lib/stag <<'EOF'
(library (name inline_lib) (c_sources helper.c))
EOF
cat > inline_lib/helper.c <<'EOF'
#include <stag_ffi.h>
#include <stdint.h>
int64_t stag_inline_probe_add(int64_t a, int64_t b) { return a * 7 + b + 3; }
int64_t stag_inline_str_sum(stag_str_t s) {
  const uint8_t *p = stag_str_data(s);
  size_t n = stag_str_len(s);
  int64_t total = 0;
  for (size_t i = 0; i < n; ++i) total += p[i];
  return total;
}
void stag_inline_bump(int32_t *x) { *x += 5; }
EOF
cat > inline_lib/api.stag <<'EOF'
external probe_add : int -> int -> int = "stag_inline_probe_add" [@@noalloc]
external str_sum : string -> int = "stag_inline_str_sum" [@@noalloc]
external bump : ptr[i32] -> unit = "stag_inline_bump" [@@noalloc]
let loop n acc =
  match Int.equal n 0 with
  | true -> acc
  | false -> loop (Int.sub n 1) (probe_add acc n)
let run (_ : unit) =
  let p = Ptr.make 10i32 in
  bump p;
  let s = str_sum "ABC" in
  let r = loop 3 1 in
  print_int (Int.add (Int.add r s) (I32.to_int p.*))
EOF
echo '(executable (name inline_app) (libraries inline_lib))' > inline_app/stag
echo 'let _ = Inline_lib.Api.run ()' > inline_app/main.stag
for level in -O0 -O2; do
  driver "$@" compile --target=native "$level" -o "inline$level" inline_app
  test "$("./inline$level")" = 889
  test "$(driver "$@" exec --jit "$level" inline_app)" = 889
done
driver "$@" compile --target=native --fast-build -j 2 -o fast-inline inline_app
test "$(./fast-inline)" = 889
for jobs in 1 2; do
  STAG_CACHE=0 driver "$@" compile --target=native -O2 --codegen-units 2 -j "$jobs" -o "split-$jobs" inline_app
  test "$(./split-"$jobs")" = 889
done
cmp split-1 split-2
split_binaries=(split-2)
# ThinLTO uses Nix-wrapped LLD on Linux (including --packaged) or Apple ld on Darwin.
if [[ $(uname) = Linux || $(uname) = Darwin ]] ||
    printf 'int main(void) { return 0; }\n' |
      "${STAG2_CLANG:-clang}" -x c - -flto=thin -flto-jobs=2 -o thin-probe 2>/dev/null; then
  (
    if ! "$packaged"; then
      export REAL_CLANG="${STAG2_CLANG:-clang}" LLVM_MODES="$PWD/modes"
      export STAG2_CLANG="$PWD/record-modes" STAG_CACHE=0
      cat > record-modes <<'EOF'
#!/bin/sh
mode=native
for arg do
  case "$arg" in -flto*) mode="$arg";; esac
done
for arg do
  case "$arg" in
    */startup.ll|*/linked.bc|*/unit-*.ll) echo "${arg##*/} $mode" >> "$LLVM_MODES" ;;
  esac
done
exec "$REAL_CLANG" "$@"
EOF
      chmod +x record-modes
    fi
    driver "$@" compile --target=native -O2 --codegen-units 2 --lto=thin -j 2 -o split-thin inline_app
    if ! "$packaged"; then
      grep -Fxq 'startup.ll native' modes
      grep -Fxq 'linked.bc -flto=thin' modes
      grep -Fxq 'unit-1.ll -flto=thin' modes
    fi
  )
  test "$(./split-thin)" = 889
  split_binaries+=(split-thin)
  driver "$@" compile --target=native -O2 --codegen-units auto --lto thin -j 2 -o split-auto-thin inline_app
  test "$(./split-auto-thin)" = 889
  driver "$@" compile --target=native -O2 --codegen-units 1 --lto=thin -j 2 -o single-thin inline_app
  test "$(./single-thin)" = 889
else
  echo 'Skipping ThinLTO inlining check (unsupported linker)' >&2
fi
for binary in "${split_binaries[@]}"; do
  objdump -d "$binary" > "$binary.dis"
  if grep -Eq '(callq?|bl)[[:space:]].*(stag_inline_probe_add|stag_rt_ffi_enter)' "$binary.dis"; then
    echo "Expected $binary to inline the noalloc helper without an FFI transition" >&2
    exit 1
  fi
done
# Verify cross-module C inlining in AOT -O2 (vs direct call at -O0) and absence of ffi_enter.
objdump -d inline-O0 > inline-O0.dis
objdump -d inline-O2 > inline-O2.dis
grep -Eq '(callq?|bl)[[:space:]].*stag_inline_probe_add' inline-O0.dis
if grep -Eq '(callq?|bl)[[:space:]].*stag_inline_probe_add' inline-O2.dis; then
  echo "Expected stag_inline_probe_add to be inlined at -O2" >&2
  exit 1
fi
if grep -Eq '(callq?|bl)[[:space:]].*stag_rt_ffi_enter' inline-O2.dis; then
  echo "Unexpected stag_rt_ffi_enter call for [@@noalloc] program" >&2
  exit 1
fi
if [[ -n ${STAG2_JIT:-} ]]; then
  # Win64 byte integers have no extension attributes. Exercise the worker
  # without a Windows SDK or linker, including mismatches in both directions.
  win_bc() {
    NIX_CFLAGS_COMPILE= clang --target=x86_64-w64-windows-gnu -fno-pic -O2 -emit-llvm -c -x "$1" -o win.bc -
  }
  win_link() {
    echo "$1" > win.ll
    "$STAG2_JIT" --link-bitcode win-linked.bc win.ll win.bc
  }
  reject_win() {
    if win_link "$1" 2>win.err; then
      echo "Accepted mismatched Win64 declaration: $1" >&2
      exit 1
    fi
    grep -qF "$2 extension mismatch" win.err
  }
  win_bc c <<< 'unsigned char probe(unsigned char x) { return x; }'
  win_link 'declare i8 @probe(i8)'
  reject_win 'declare zeroext i8 @probe(i8)' return
  reject_win 'declare i8 @probe(i8 signext)' 'parameter 0'
  win_bc ir <<< 'define zeroext i8 @probe(i8 signext %x) { ret i8 %x }'
  reject_win 'declare i8 @probe(i8 signext)' return
  reject_win 'declare zeroext i8 @probe(i8)' 'parameter 0'
fi
if [[ -n ${STAG2_JIT:-} ]] && command -v opt >/dev/null 2>&1; then
  driver "$@" compile --target=llvm -o inline.ll inline_app
  clang -O2 -fPIC -I"$STAG2_LIBDIR/backends/native/include" -c -emit-llvm inline_lib/helper.c -o inline-helper.bc
  "$STAG2_JIT" --link-bitcode inline-linked.bc inline.ll inline-helper.bc
  opt -O2 -S inline-linked.bc -o inline-opt.ll
  if grep -q 'call .*@stag_inline_probe_add(' inline-opt.ll; then
    echo "Expected stag_inline_probe_add call to be inlined in linked IR at -O2" >&2
    exit 1
  fi
  if grep -q 'call i64 @stag_rt_ffi_enter(' inline-opt.ll; then
    echo "Unexpected stag_rt_ffi_enter call in linked IR for [@@noalloc] program" >&2
    exit 1
  fi
fi

# Cross the automatic split threshold with live calls to a noalloc C function.
# The recorder counts LLVM object compilations, excluding the C object and link.
if ! "$packaged"; then
  (
    steps=256
    calls=64
    mkdir split_app
    echo '(executable (name split_app) (libraries inline_lib))' > split_app/stag
    {
      echo 'let step0 x = x'
      for ((i=1; i<=steps; i++)); do
        echo "let step$i x ="
        for ((j=0; j<calls; j++)); do
          echo '  let nonrec x = Inline_lib.Api.probe_add 0 x in'
        done
        echo "  step$((i-1)) x"
      done
      echo "let _ = print_int (step$steps 0)"
    } > split_app/main.stag
    export REAL_CLANG="${STAG2_CLANG:-clang}" LLVM_OBJECTS="$PWD/objects"
    export STAG2_CLANG="$PWD/record-clang" STAG_CACHE_DIR="$PWD/split-cache"
    cat > record-clang <<'EOF'
#!/bin/sh
for arg do
  if [ "$arg" = -c ]; then
    for file do
      case "$file" in *.ll) echo object >> "$LLVM_OBJECTS"; break;; esac
    done
    break
  fi
done
exec "$REAL_CLANG" "$@"
EOF
    chmod +x record-clang
    check_split() {
      local name=$1 expected=$2
      shift 2
      : > "$LLVM_OBJECTS"
      driver "$@"
      local objects
      objects=$(wc -l < "$LLVM_OBJECTS")
      echo "$name compiled $objects LLVM objects"
      if [ "$expected" = multi ]; then
        test "$objects" -gt 1
      else
        test "$objects" -eq "$expected"
      fi
      test "$(./"$name")" = "$((3 * steps * calls))"
    }
    STAG_CACHE=0 check_split auto-1 multi "$@" compile --target=native -O0 -j 1 -o auto-1 split_app
    STAG_CACHE=0 check_split auto-2 multi "$@" compile --target=native -O0 -j 2 -o auto-2 split_app
    cmp auto-1 auto-2
    for jobs in 1 2; do
      # Two code buckets plus the standalone startup object.
      STAG_CACHE=0 check_split "fixed-$jobs" 3 "$@" compile --target=native -O0 --codegen-units 2 -j "$jobs" -o "fixed-$jobs" split_app
    done
    cmp fixed-1 fixed-2
  )
fi

# Cached -O2 AOT with c_sources must not depend on STAG2_RUNTIME_BC.
if ! "$packaged"; then
  (
    export STAG_CACHE_DIR="$PWD/aot-no-rtbc" STAG_CACHE=1
    export STAG2_RUNTIME_BC="$PWD/nonexistent-runtime.bc"
    driver "$@" compile --target=native -O2 -o inline-no-rtbc inline_app
    test "$(./inline-no-rtbc)" = 889
  )
fi

# Multiversion C fixture: an __attribute__((target("avx2"))) function placed
# FIRST must NOT taint Stag callers with avx2 or be inlined into baseline Stag,
# while a baseline helper placed SECOND must still inline cleanly at -O2.
if [[ $(uname -m) == x86_64 ]]; then
  mkdir mv_lib mv_app
  echo '(library (name mv_lib) (c_sources mv.c))' > mv_lib/stag
  cat > mv_lib/mv.c <<'EOF'
#include <stdint.h>
__attribute__((target("avx2")))
int64_t stag_mv_avx2_first(int64_t a, int64_t b) { return a * 5 + b; }
int64_t stag_mv_base_second(int64_t a, int64_t b) { return a * 7 + b + 3; }
EOF
  cat > mv_lib/api.stag <<'EOF'
external mv_avx2 : int -> int -> int = "stag_mv_avx2_first" [@@noalloc]
external mv_base : int -> int -> int = "stag_mv_base_second" [@@noalloc]
let run (use_avx2 : bool) =
  let x = match use_avx2 with true -> mv_avx2 2 3 | false -> mv_base 2 3 in
  print_int x
EOF
  echo '(executable (name mv_app) (libraries mv_lib))' > mv_app/stag
  echo 'let _ = Mv_lib.Api.run (Int.gt (Core.List.length (argv ())) 99)' > mv_app/main.stag
  driver "$@" compile --target=native -O2 -o mv-o2 mv_app
  test "$(./mv-o2)" = 20
  test "$(driver "$@" exec --jit -O2 mv_app)" = 20
  objdump -d mv-o2 > mv-o2.dis
  if grep -Eq '(callq?|bl)[[:space:]].*stag_mv_base_second' mv-o2.dis; then
    echo "Expected baseline stag_mv_base_second to be inlined at -O2" >&2
    exit 1
  fi
  grep -Eq '(callq?|bl)[[:space:]].*stag_mv_avx2_first' mv-o2.dis
  if [[ -n ${STAG2_JIT:-} ]] && command -v opt >/dev/null 2>&1; then
    driver "$@" compile --target=llvm -o mv.ll mv_app
    clang -O2 -fPIC -c -emit-llvm mv_lib/mv.c -o mv-helper.bc
    "$STAG2_JIT" --link-bitcode mv-linked.bc mv.ll mv-helper.bc
    opt -O2 -S mv-linked.bc -o mv-opt.ll
    if grep -q 'call .*@stag_mv_base_second(' mv-opt.ll; then
      echo "Expected stag_mv_base_second to be inlined in linked IR" >&2
      exit 1
    fi
    grep -q 'call .*@stag_mv_avx2_first(' mv-opt.ll
    # Stag main must not inherit avx2 from stag_mv_avx2_first.
    main_attr=$(grep -E '^define .*@main\(' mv-opt.ll | sed -n 's/.*#\([0-9][0-9]*\).*/\1/p')
    if [[ -n "$main_attr" ]] && grep -E "^attributes #$main_attr = " mv-opt.ll | grep -q 'avx2'; then
      echo "Stag main unexpectedly inherited avx2 target-features" >&2
      exit 1
    fi
  fi
fi

# Reject user C bitcode defining reserved runtime/host symbols or mismatching C ABI (both -O0 and -O2).
mkdir bad_sym_lib bad_sym_app
echo '(library (name bad_sym_lib) (c_sources bad_sym.c))' > bad_sym_lib/stag
cat > bad_sym_lib/bad_sym.c <<'EOF'
#include <stdint.h>
void stag_rt_collect(void *rt) { (void)rt; }
int64_t ok_fn(int64_t x) { return x + 1; }
EOF
cat > bad_sym_lib/api.stag <<'EOF'
external ok_fn : int -> int = "ok_fn" [@@noalloc]
let run (_ : unit) = print_int (ok_fn 1)
EOF
echo '(executable (name bad_sym_app) (libraries bad_sym_lib))' > bad_sym_app/stag
echo 'let _ = Bad_sym_lib.Api.run ()' > bad_sym_app/main.stag
if driver "$@" compile --target=native -O2 -o bad-sym bad_sym_app 2>bad-sym.err; then
  echo "Expected reserved runtime symbol in user C bitcode to be rejected (AOT)" >&2
  exit 1
fi
grep -Fq 'cannot define reserved symbol' bad-sym.err
for opt in -O0 -O2; do
  if driver "$@" exec --jit "$opt" bad_sym_app 2>bad-sym-jit.err; then
    echo "Expected reserved runtime symbol in user C bitcode to be rejected (JIT $opt)" >&2
    exit 1
  fi
  grep -Fq 'cannot define reserved symbol' bad-sym-jit.err
done

mkdir bad_host_lib bad_host_app
echo '(library (name bad_host_lib) (c_sources bad_host.c))' > bad_host_lib/stag
cat > bad_host_lib/bad_host.c <<'EOF'
#include <stdint.h>
void stag_host_fake(void) {}
int64_t ok_host_fn(int64_t x) { return x + 1; }
EOF
cat > bad_host_lib/api.stag <<'EOF'
external ok_host_fn : int -> int = "ok_host_fn" [@@noalloc]
let run (_ : unit) = print_int (ok_host_fn 1)
EOF
echo '(executable (name bad_host_app) (libraries bad_host_lib))' > bad_host_app/stag
echo 'let _ = Bad_host_lib.Api.run ()' > bad_host_app/main.stag
if driver "$@" compile --target=native -O2 -o bad-host bad_host_app 2>bad-host.err; then
  echo "Expected reserved stag_host_ symbol in user C bitcode to be rejected (AOT)" >&2
  exit 1
fi
grep -Fq 'cannot define reserved symbol' bad-host.err
if driver "$@" exec --jit -O0 bad_host_app 2>bad-host-jit.err; then
  echo "Expected reserved stag_host_ symbol in user C bitcode to be rejected (JIT -O0)" >&2
  exit 1
fi
grep -Fq 'cannot define reserved symbol' bad-host-jit.err

mkdir bad_abi_lib bad_abi_app
echo '(library (name bad_abi_lib) (c_sources bad_abi.c))' > bad_abi_lib/stag
cat > bad_abi_lib/bad_abi.c <<'EOF'
#include <stdint.h>
int64_t bad_sig(int64_t x) { return x + 1; }
EOF
cat > bad_abi_lib/api.stag <<'EOF'
external bad_sig : i32 -> i32 = "bad_sig" [@@noalloc]
let run (_ : unit) = print_int (I32.to_int (bad_sig 1i32))
EOF
echo '(executable (name bad_abi_app) (libraries bad_abi_lib))' > bad_abi_app/stag
echo 'let _ = Bad_abi_lib.Api.run ()' > bad_abi_app/main.stag
if driver "$@" compile --target=native -O2 -o bad-abi bad_abi_app 2>bad-abi.err; then
  echo "Expected C ABI signature mismatch in user C bitcode to be rejected (AOT)" >&2
  exit 1
fi
grep -Fq 'C ABI' bad-abi.err
for opt in -O0 -O2; do
  if driver "$@" exec --jit "$opt" bad_abi_app 2>bad-abi-jit.err; then
    echo "Expected C ABI signature mismatch in user C bitcode to be rejected (JIT $opt)" >&2
    exit 1
  fi
  grep -Fq 'C ABI' bad-abi-jit.err
done

# Reject aggregate byval/sret ABI attributes disguised as opaque ptr handle, and non-function globals.
mkdir bad_byval_lib bad_byval_app
echo '(library (name bad_byval_lib) (c_sources bad_byval.c))' > bad_byval_lib/stag
cat > bad_byval_lib/bad_byval.c <<'EOF'
#include <stdint.h>
struct Big { int64_t a, b, c, d; };
int64_t take_big(struct Big s) { return s.a + s.b + s.c + s.d; }
struct Big make_big(void) { struct Big s = {1, 2, 3, 4}; return s; }
void *make_dummy(void) { return (void *)0; }
EOF
cat > bad_byval_lib/api.stag <<'EOF'
type h
external make_dummy : unit -> h = "make_dummy" [@@noalloc]
external take_big : h -> int = "take_big" [@@noalloc]
external make_big : h -> unit = "make_big" [@@noalloc]
let run (_ : unit) =
  let p = make_dummy () in
  make_big p;
  print_int (take_big p)
EOF
echo '(executable (name bad_byval_app) (libraries bad_byval_lib))' > bad_byval_app/stag
echo 'let _ = Bad_byval_lib.Api.run ()' > bad_byval_app/main.stag
if driver "$@" compile --target=native -O2 -o bad-byval bad_byval_app 2>bad-byval.err; then
  echo "Expected aggregate byval/sret C ABI mismatch to be rejected (AOT)" >&2
  exit 1
fi
grep -Fq 'C ABI' bad-byval.err
for opt in -O0 -O2; do
  if driver "$@" exec --jit "$opt" bad_byval_app 2>bad-byval-jit.err; then
    echo "Expected aggregate byval/sret C ABI mismatch to be rejected (JIT $opt)" >&2
    exit 1
  fi
  grep -Fq 'C ABI' bad-byval-jit.err
done

mkdir bad_gv_lib bad_gv_app
echo '(library (name bad_gv_lib) (c_sources bad_gv.c))' > bad_gv_lib/stag
cat > bad_gv_lib/bad_gv.c <<'EOF'
#include <stdint.h>
int64_t not_a_func = 7;
EOF
cat > bad_gv_lib/api.stag <<'EOF'
external not_a_func : unit -> int = "not_a_func" [@@noalloc]
let run (_ : unit) = print_int (not_a_func ())
EOF
echo '(executable (name bad_gv_app) (libraries bad_gv_lib))' > bad_gv_app/stag
echo 'let _ = Bad_gv_lib.Api.run ()' > bad_gv_app/main.stag
if driver "$@" compile --target=native -O2 -o bad-gv bad_gv_app 2>bad-gv.err; then
  echo "Expected non-function global variable collision to be rejected (AOT)" >&2
  exit 1
fi
grep -Fq 'is not a function definition' bad-gv.err
for opt in -O0 -O2; do
  if driver "$@" exec --jit "$opt" bad_gv_app 2>bad-gv-jit.err; then
    echo "Expected non-function global variable collision to be rejected (JIT $opt)" >&2
    exit 1
  fi
  grep -Fq 'is not a function definition' bad-gv-jit.err
done

# A misannotated [@@noalloc] C function calling stag_str_new must abort with SIGABRT.
mkdir bad_noalloc_lib bad_noalloc
cat > bad_noalloc_lib/stag <<'EOF'
(library (name bad_noalloc_lib) (c_sources bad.c))
EOF
cat > bad_noalloc_lib/bad.c <<'EOF'
#include <stag_ffi.h>
#include <stdint.h>
int64_t bad_alloc(void) {
  (void)stag_str_new((const uint8_t *)"oops", 4);
  return 0;
}
EOF
cat > bad_noalloc_lib/api.stag <<'EOF'
external bad_alloc : unit -> int = "bad_alloc" [@@noalloc]
let run (_ : unit) = print_int (bad_alloc ())
EOF
echo '(executable (name bad_noalloc) (libraries bad_noalloc_lib))' > bad_noalloc/stag
echo 'let _ = Bad_noalloc_lib.Api.run ()' > bad_noalloc/main.stag
driver "$@" compile --target=native -O2 -o bad-noalloc bad_noalloc
abrt_rc=0
(ulimit -c 0; ./bad-noalloc) || abrt_rc=$?
if [[ "$abrt_rc" -le 128 ]] || [[ "$(kill -l $((abrt_rc - 128)))" != ABRT ]]; then
  echo "Expected SIGABRT from misannotated [@@noalloc] (AOT), got exit $abrt_rc" >&2
  exit 1
fi
abrt_sig=$(kill -l ABRT)
jit_rc=0
(ulimit -c 0; driver "$@" exec --jit -O2 bad_noalloc) 2>bad-noalloc-jit.err || jit_rc=$?
if [[ "$jit_rc" -eq 0 ]] || ! grep -Fq "Terminated by signal $abrt_sig" bad-noalloc-jit.err; then
  cat bad-noalloc-jit.err >&2
  echo "Expected SIGABRT (signal $abrt_sig) from misannotated [@@noalloc] (JIT), got exit $jit_rc" >&2
  exit 1
fi

mkdir mismatch
echo '(executable (name mismatch))' > mismatch/stag
reject() {
  if driver "$@" >stdout 2>diagnostics; then
    echo "Unexpected success: $*" >&2
    exit 1
  fi
  grep -E 'mismatch/main.stag:2:[0-9]+: unsupported-external' diagnostics
}
cat > mismatch/main.stag <<'EOF'
external f : int -> int = "f"
let _ = print_int (f 1)
EOF
reject "$@" compile --target=js mismatch
reject "$@" compile --target=browser mismatch
reject "$@" exec --interpreter mismatch
reject "$@" exec --js mismatch
cat > mismatch/main.stag <<'EOF'
external f : int -> int = "f" [@@js]
let _ = print_int (f 1)
EOF
reject "$@" compile --target=native mismatch
reject "$@" exec mismatch
reject "$@" exec --jit mismatch

cat > mismatch/main.stag <<'EOF'
external f : int -> int = "f"
let x = .~(match f 1 with 1 -> .< 1 >. | _ -> .< 2 >.)
let _ = print_int x
EOF
if driver "$@" compile --target=llvm mismatch 2>diagnostics; then
  echo "C external unexpectedly executed in a splice" >&2
  exit 1
fi
grep -E 'mismatch/main.stag:2:[0-9]+: splice-evaluation: C external requires native execution' diagnostics

for symbol in main stag_str_new malloc; do
  printf 'external f : int -> int = "%s"\nlet _ = print_int (f 1)\n' "$symbol" > mismatch/main.stag
  if driver "$@" compile --target=llvm mismatch 2>diagnostics; then exit 1; fi
  grep -E 'mismatch/main.stag:2:[0-9]+: conflicting-c-symbol' diagnostics
done

# Matching libc signatures reuse the runtime imports.
cat > mismatch/main.stag <<'EOF'
type memory
external allocate : u64 -> memory = "malloc"
external release : memory -> unit = "free"
let _ = release (allocate 16u64)
EOF
driver "$@" exec --jit mismatch

# Even exact machine signatures cannot expose runtime-only helpers.
cat > mismatch/main.stag <<'EOF'
type handle
external input : handle -> handle -> handle -> i32 = "stag_input"
let f = input
let _ = print_int (match f with _ -> 0)
EOF
if driver "$@" compile --target=llvm mismatch 2>diagnostics; then exit 1; fi
grep -F 'conflicting-c-symbol' diagnostics
echo 'long offset(void) { return 2; }' > lib/base.c
echo '#include <stdio.h>' >> lib/base.c
echo '__attribute__((destructor)) static void stray(void) { putchar(65); }' >> lib/base.c
if driver "$@" test --jit suite 2>diagnostics; then exit 1; fi
grep -F 'Unexpected guest output after the last test checkpoint' diagnostics
if driver "$@" test suite 2>diagnostics; then exit 1; fi
grep -F 'Unexpected guest output after the last test checkpoint' diagnostics

# Reject process-wide callbacks introduced by a C translation unit in batch mode.
echo '#include <stdlib.h>' >> lib/base.c
echo 'void forbidden(void) { exit(0); }' >> lib/base.c
if driver "$@" test --jit suite 2>diagnostics; then exit 1; fi
grep -F 'exit requires --exec' diagnostics
