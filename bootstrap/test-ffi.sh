#!/usr/bin/env bash
# Pass the project driver command, including its launcher if necessary.
set -euo pipefail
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
    (unset STAG2_JIT STAG2_CLANG STAG2_LIBDIR STAG2_NODE STAG2_RUNTIME_A STAG2_RUNTIME_BC; export PATH=/no-system-tools; "$@")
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
    driver "$@" compile --target=native "$level" -o run app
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
driver "$@" bench -Ofoo
for flags in 'compile --target=llvm -O2 guest' 'compile --target -O2 native app' '-O2 exec --jit app' 'compile --target=browser -O2 guest' 'test --js -O2 suite' 'test --jit -O4' 'exec --jit -O4 app' 'compile -O4 --target=native app' 'test -O1' 'exec -O0 app' 'compile --target=js -O3 app'; do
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
reject "$@" exec mismatch
cat > mismatch/main.stag <<'EOF'
external f : int -> int = "f" [@@js]
let _ = print_int (f 1)
EOF
reject "$@" compile --target=native mismatch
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

# Reject process-wide callbacks introduced by a C translation unit in batch mode.
echo '#include <stdlib.h>' >> lib/base.c
echo 'void forbidden(void) { exit(0); }' >> lib/base.c
if driver "$@" test --jit suite 2>diagnostics; then exit 1; fi
grep -F 'exit requires --exec' diagnostics
