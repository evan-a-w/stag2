#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/../../.."
source bootstrap/native-tools.sh
ulimit -c 0
exec </dev/null

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cc=${CC:-clang}
cxx=${CXX:-clang++}

if [[ "$(uname -s)" == "Linux" ]] && command -v setarch >/dev/null 2>&1 &&
   setarch "$(uname -m)" -R true >/dev/null 2>&1; then
  asan_run() { setarch "$(uname -m)" -R "$@"; }
else
  asan_run() { "$@"; }
fi

echo "=== Building libstag_vm.a & libstag_interop.a ==="
bash backends/native/vm/build.sh "$work"
bash backends/native/interop/build.sh "$work"
test -r "$work/libstag_vm.a"
test -r "$work/libstag_interop.a"

inc=(-Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/vm -Ibackends/native/jit -Ibackends/native/interop)
llvm_cxxflags=($(llvm-config --cxxflags))
llvm_inc=$(llvm-config --includedir)
llvm_link=($(llvm-config --ldflags --libs orcjit native irreader passes --system-libs))

echo "=== Compiling test_interop (-O0, -O2, and ASan+UBSan) ==="
"$cxx" "${llvm_cxxflags[@]}" -isystem "$llvm_inc" -std=c++17 -Wall -Wextra -Werror -O2 "${inc[@]}" \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.O2.o"
"$cc" -std=c11 -Wall -Wextra -Werror -O0 -Wp,-U_FORTIFY_SOURCE "${inc[@]}" \
  -c backends/native/interop/stag_interop.c -o "$work/stag_interop.O0.o"
"$cc" -std=c11 -Wall -Wextra -Werror -O0 -Wp,-U_FORTIFY_SOURCE "${inc[@]}" \
  -c backends/native/interop/test_interop.c -o "$work/test_interop.O0.o"
"$cxx" -O0 -pthread "$work/test_interop.O0.o" "$work/stag_interop.O0.o" "$work/stag_orc.O2.o" \
  "$work/libstag_vm.a" "$STAG2_RUNTIME_A" -lm -ldl "${llvm_link[@]}" -o "$work/test_interop_O0"

"$cc" -std=c11 -Wall -Wextra -Werror -O2 "${inc[@]}" \
  -c backends/native/interop/test_interop.c -o "$work/test_interop.O2.o"
"$cxx" -O2 -pthread "$work/test_interop.O2.o" "$work/libstag_interop.a" "$work/stag_orc.O2.o" \
  "$work/libstag_vm.a" "$STAG2_RUNTIME_A" -lm -ldl "${llvm_link[@]}" -o "$work/test_interop_O2"

asan_flags=(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/vm/stag_vm.c -o "$work/stag_vm.asan.o"
"$cc" -Wall -Wextra -Werror "${asan_flags[@]}" -fPIC \
  -c backends/native/vm/stag_vm_abi.S -o "$work/stag_vm_abi.asan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/stag_interop.c -o "$work/stag_interop.asan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/test_interop.c -o "$work/test_interop.asan.o"
"$cxx" "${llvm_cxxflags[@]}" -isystem "$llvm_inc" -std=c++17 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.asan.o"
"$cxx" "${asan_flags[@]}" -pthread \
  "$work/test_interop.asan.o" "$work/stag_interop.asan.o" "$work/stag_orc.asan.o" \
  "$work/stag_vm.asan.o" "$work/stag_vm_abi.asan.o" "$STAG2_RUNTIME_A" \
  -lm -ldl "${llvm_link[@]}" -o "$work/test_interop_asan"

echo "=== Running C11 + LLVM-IR cross-tier unit & stress suite ==="
for dbg in 0 1; do
  echo "--- -O0 binary, ORC -O0, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_interop_O0" --opt 0
  echo "--- -O2 binary, ORC -O2, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_interop_O2" --opt 2
  echo "--- ASan+UBSan+LSan, ORC -O0, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg asan_run "$work/test_interop_asan" --opt 0
  echo "--- ASan+UBSan+LSan, ORC -O2, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg asan_run "$work/test_interop_asan" --opt 2
done

echo "=== Running Real Stag-Language End-to-End Cross-Tier & Live Tier-Up Suite ==="
cat > "$work/interop_prog.stag" <<'STAG'
external interop_tier_phase : int -> int = "interop_tier_phase"

exception My_exn of int * string

type big = {
  s1 : string;
  n1 : int;
  s2 : string;
  d1 : f64;
  n2 : int;
  n3 : int;
}

let check msg ok = match ok with true -> () | false -> raise (Failure msg)

let make_big tag x d =
  {
    s1 = String.append "big:" tag;
    n1 = Int.mul x 10;
    s2 = String.append tag ":end";
    d1 = F64.add d 0.5;
    n2 = Int.add x 100;
    n3 = Int.add x 200;
  }

let verify_big b expected_n1 expected_d1 =
  check "big s1" (String.equal b.s1 "big:ok");
  check "big s2" (String.equal b.s2 "ok:end");
  check "big n1" (Int.equal b.n1 expected_n1);
  check "big d1" (F64.equal b.d1 expected_d1);
  Int.add b.n1 (Int.add b.n2 b.n3)

let make_adder base tag =
  let prefix = String.append tag ":" in
  fun x ->
    let s = String.append prefix (Int.to_string (Int.add base x)) in
    Int.add (String.length s) (Int.add base x)

let compose f g = fun x -> f (g x)

(* Mutable GC-pointer globals shared across Tier-0 VM <-> Tier-1 ORC! *)
let g_box = Ptr.make (make_big "ok" 1 1.0)
let g_clo = Ptr.make (make_adder 10 "init")

let read_g_box expected_n1 expected_d1 =
  verify_big g_box.* expected_n1 expected_d1

let update_g_box x d =
  g_box.* <- make_big "ok" x d

(* Adjacent user-exception raisers & catchers ensure both Tier-1 -> Tier-0 and
   Tier-0 -> Tier-1 cross-tier user exception throw/catch during odd/even split! *)
let raise_my_exn_a n tag =
  region_ (
    let p = stack_ Ptr.make n in
    match Int.equal p.* 0 with
    | true -> raise (My_exn (Int.add n 77, String.append "a:" tag))
    | false -> Int.add p.* 100
  )

let raise_my_exn_b n tag =
  region_ (
    let p = stack_ Ptr.make n in
    match Int.equal p.* 0 with
    | true -> raise (My_exn (Int.add n 88, String.append "b:" tag))
    | false -> Int.add p.* 200
  )

let catch_my_exn_a f n tag =
  match f n tag with
  | v -> v
  | exception My_exn (k, msg) -> Int.add k (String.length msg)

let catch_my_exn_b f n tag =
  match f n tag with
  | v -> v
  | exception My_exn (k, msg) -> Int.add (Int.mul k 2) (String.length msg)

let wide10 a0 a1 a2 a3 a4 a5 a6 a7 a8 a9 =
  Int.add a0 (Int.add a1 (Int.add a2 (Int.add a3 (Int.add a4
    (Int.add a5 (Int.add a6 (Int.add a7 (Int.add a8 a9))))))))

let wide_mixed a0 a1 a2 a3 a4 a5 a6 a7 f0 f1 f2 f3 f4 f5 f6 f7 f8 s =
  let isum = Int.add a0 (Int.add a1 (Int.add a2 (Int.add a3
    (Int.add a4 (Int.add a5 (Int.add a6 a7)))))) in
  let fsum = F64.add f0 (F64.add f1 (F64.add f2 (F64.add f3
    (F64.add f4 (F64.add f5 (F64.add f6 (F64.add f7 f8))))))) in
  check "wide_mixed fsum" (F64.equal fsum 45.0);
  Int.add isum (String.length s)

let exclave_box n = exclave_ stack_ Box.make (Int.mul n 3)

let regional_work x =
  region_ (
    let p = stack_ Ptr.make x in
    let q = exclave_box p.* in
    Int.add p.* q.*
  )

let exn_leaf n =
  region_ (
    let p = stack_ Ptr.make n in
    match Int.equal p.* 0 with
    | true -> raise (Failure "boom")
    | false -> Int.add p.* 10
  )

let exn_mid f n =
  region_ (
    let p = stack_ Ptr.make (Int.add n 1) in
    Int.add p.* (f n)
  )

let exn_catch f n =
  match exn_mid f n with
  | v -> v
  | exception Failure msg ->
    check "caught failure msg" (String.equal msg "boom");
    999

let coro_child seed = fun (x : int) =>
  let a = yield (Int.add seed x) in
  let b = yield (Int.add a 10) in
  Int.add seed (Int.add a b)

let coro_parent seed = fun (x : int) =>
  let r = yield_from (coro_child seed) x in
  let c = yield (Int.add r 1) in
  Int.add r c

let show_step s =
  match s with
  | Yield n -> print_string "Y:"; print_endline (Int.to_string n)
  | Return n -> print_string "R:"; print_endline (Int.to_string n)

let run_suite (_ : unit) =
  (* Phase 0: Tier-0 VM creates live closures, mutates shared GC globals,
     exercises user exceptions, and pauses a live coroutine *)
  let add10 = make_adder 10 "t0" in
  let add20 = make_adder 20 "t0" in
  let comp_fn = compose add10 add20 in
  let exn_clo = fun n -> raise_my_exn_a n "clo" in
  print_endline (Int.to_string (read_g_box 10 1.5));
  update_g_box 2 2.0;
  g_clo.* <- add10;
  print_endline (Int.to_string (g_clo.* 7));
  print_endline (Int.to_string (catch_my_exn_a raise_my_exn_a 0 "p0"));
  let mut co = coro_parent 100 in
  show_step (resume (&co) 5);
  print_endline (Int.to_string (add10 7));
  print_endline (Int.to_string (comp_fn 3));
  print_endline (Int.to_string (verify_big (make_big "ok" 4 4.0) 40 4.5));
  print_endline (Int.to_string (wide10 1 2 3 4 5 6 7 8 9 10));
  print_endline (Int.to_string (wide_mixed 1 2 3 4 5 6 7 8 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 "stag"));
  print_endline (Int.to_string (regional_work 11));
  print_endline (Int.to_string (exn_catch exn_leaf 0));
  print_endline (Int.to_string (exn_catch exn_leaf 5));

  (* Phase 1: Selectively tier up half the functions -> mixed Compiled <-> VM! *)
  check "phase 1" (Int.equal (interop_tier_phase 1) 1);
  (* Read & mutate shared GC-pointer globals across Tier-0 <-> Tier-1! *)
  print_endline (Int.to_string (read_g_box 20 2.5));
  update_g_box 3 3.0;
  print_endline (Int.to_string (g_clo.* 7));
  g_clo.* <- make_adder 10 "t1";
  print_endline (Int.to_string (g_clo.* 7));
  (* Cross-tier user-defined exception in BOTH directions (T1->T0 and T0->T1)! *)
  print_endline (Int.to_string (catch_my_exn_a raise_my_exn_a 0 "p1"));
  print_endline (Int.to_string (catch_my_exn_a raise_my_exn_b 0 "p1"));
  print_endline (Int.to_string (catch_my_exn_b raise_my_exn_a 0 "p1"));
  print_endline (Int.to_string (catch_my_exn_b raise_my_exn_b 0 "p1"));
  print_endline (Int.to_string (catch_my_exn_a (fun n _ -> exn_clo n) 0 ""));
  let mut co_copy = copy co in
  show_step (resume (&co) 20);
  show_step (resume (&co_copy) 30);
  print_endline (Int.to_string (add10 7));
  print_endline (Int.to_string (comp_fn 3));
  print_endline (Int.to_string (verify_big (make_big "ok" 5 5.0) 50 5.5));
  print_endline (Int.to_string (wide10 10 20 30 40 50 60 70 80 90 100));
  print_endline (Int.to_string (wide_mixed 1 2 3 4 5 6 7 8 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 "mixed"));
  print_endline (Int.to_string (regional_work 12));
  print_endline (Int.to_string (exn_catch exn_leaf 0));
  print_endline (Int.to_string (exn_catch exn_leaf 6));

  (* Phase 2: Full in-place atomic tier-up while live closures, globals & coroutines stay alive! *)
  check "phase 2" (Int.equal (interop_tier_phase 2) 2);
  print_endline (Int.to_string (read_g_box 30 3.5));
  update_g_box 7 7.0;
  print_endline (Int.to_string (read_g_box 70 7.5));
  print_endline (Int.to_string (g_clo.* 7));
  g_clo.* <- make_adder 10 "t2";
  print_endline (Int.to_string (g_clo.* 7));
  print_endline (Int.to_string (catch_my_exn_a raise_my_exn_b 0 "p2"));
  print_endline (Int.to_string (catch_my_exn_b raise_my_exn_a 0 "p2"));
  print_endline (Int.to_string (catch_my_exn_a (fun n _ -> exn_clo n) 0 ""));
  show_step (resume (&co) 40);
  show_step (resume (&co) 50);
  show_step (resume (&co_copy) 60);
  show_step (resume (&co_copy) 70);
  free co;
  free co_copy;
  print_endline (Int.to_string (add10 7));
  print_endline (Int.to_string (comp_fn 3));
  print_endline (Int.to_string (verify_big (make_big "ok" 6 6.0) 60 6.5));
  print_endline (Int.to_string (wide10 1 2 3 4 5 6 7 8 9 10));
  print_endline (Int.to_string (wide_mixed 1 2 3 4 5 6 7 8 1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 "compiled"));
  print_endline (Int.to_string (regional_work 13));
  print_endline (Int.to_string (exn_catch exn_leaf 0));
  print_endline (Int.to_string (exn_catch exn_leaf 7));

  (* Phase 3: Assert zero additional Tier-0 VM calls occurred since Phase 2! *)
  check "phase 3" (Int.equal (interop_tier_phase 3) 3)

let _ = run_suite ()
STAG

stag_tool "$STAG2_BUILD" compile --target=js -o "$work/gen.mjs" native_mono_gen
bootstrap/node "$work/gen.mjs" --vm-plain "$work/interop_prog.stag" "$work/prog.plain.svm"
bootstrap/node "$work/gen.mjs" --vm "$work/interop_prog.stag" "$work/prog.opt.svm"
bootstrap/node "$work/gen.mjs" --tiered-module-plain stag_i3_mod "$work/interop_prog.stag" "$work/prog.plain.ll"
bootstrap/node "$work/gen.mjs" --tiered-module stag_i3_mod "$work/interop_prog.stag" "$work/prog.opt.ll"

# Verify Emit.tiered_module_ invariants directly on the real Stag program IR!
for variant in plain opt; do
  ir="$work/prog.$variant.ll"
  grep -q 'define void @stag_i3_mod_bind(' "$ir"
  grep -q '@stag_i3_mod_meta = constant ' "$ir"
  grep -q '@stag_i3_mod_fns = constant ' "$ir"
  grep -q '@stag\.shared\.g\.' "$ir"
  grep -q '@stag\.shared\.s\.' "$ir"
  grep -q '@stag\.exn_id\.' "$ir"
  grep -q '@stag\.shared\.stub\.' "$ir"
  ! grep -q '@stag\.global\.' "$ir"
  ! grep -q '@stag\.static\.' "$ir"
  ! grep -q '@stag\.blocks' "$ir"
  ! grep -q 'stag_rt_register_roots' "$ir"
  ! grep -q 'stag_rt_register_static_blocks' "$ir"
  ! grep -q 'stag_rt_alloc_exn_tag' "$ir"
  ! grep -q 'store ptr @stag\.fn\.' "$ir"
done

# Expected output: compute deterministically from the exact Stag program!
cat > "$work/expected.out" <<'EOF'
312
22
81
Y:105
22
43
348
55
40
44
999
21
324
22
22
81
92
158
180
82
Y:30
Y:40
22
43
360
550
41
48
999
23
336
384
22
22
92
158
82
Y:161
R:210
Y:191
R:260
22
43
372
55
44
52
999
25
EOF

real_runs=0
for variant in plain opt; do
  for mode in --real-stag --real-stag-full; do
    for dbg in 0 1; do
      STAG_GC_DEBUG=$dbg "$work/test_interop_O0" "$mode" 0 \
        "$work/prog.$variant.svm" "$work/prog.$variant.ll" stag_i3_mod > "$work/actual.out"
      cmp "$work/expected.out" "$work/actual.out"
      ((real_runs += 1))

      STAG_GC_DEBUG=$dbg "$work/test_interop_O2" "$mode" 2 \
        "$work/prog.$variant.svm" "$work/prog.$variant.ll" stag_i3_mod > "$work/actual.out"
      cmp "$work/expected.out" "$work/actual.out"
      ((real_runs += 1))
    done

    STAG_GC_DEBUG=1 asan_run "$work/test_interop_asan" "$mode" 2 \
      "$work/prog.$variant.svm" "$work/prog.$variant.ll" stag_i3_mod > "$work/actual.out"
    cmp "$work/expected.out" "$work/actual.out"
    ((real_runs += 1))
  done
done
echo "Real Stag-language cross-tier & live tier-up tests passed ($real_runs runs)!"

echo "=== Verifying AArch64 -O0/-O2/-O3 codegen on actually emitted stubs & bridges ==="
"$work/test_interop_O2" --dump-arm64-ir "$work/emitted_stub.ll" "$work/emitted_bridge.ll"
for ir_file in "$work/emitted_stub.ll" "$work/emitted_stub.ll.42" \
               "$work/emitted_bridge.ll" "$work/emitted_bridge.ll.42"; do
  for ol in 0 2 3; do
    opt -mtriple=arm64-apple-macos -passes="default<O$ol>" -S "$ir_file" -o "$ir_file.o$ol.ll"
    llc -mtriple=arm64-apple-macos -O"$ol" "$ir_file.o$ol.ll" -o "$ir_file.o$ol.s"
    if awk '/^define .*tailcc |call tailcc /{
        matched++;
        s = $0;
        sub(/^[^(]*\(/, "", s);
        sub(/\).*$/, "", s);
        n = split(s, a, ","); g = 0; f = 0;
        for (i = 1; i <= n; i++) {
          if (a[i] ~ /float|double/) f++; else if (a[i] ~ /[^[:space:]]/) g++;
        }
        if (g > 8 || f > 8) exit 1;
      }
      END { if (matched == 0) exit 2 }' "$ir_file.o$ol.ll"; then :; else
      echo "Emitted IR $ir_file (-O$ol) failed AArch64 tailcc register-cap check!" >&2
      exit 1
    fi
    if awk '/^\tblr?\t/{prev=1; next} prev && /^\tsub\tsp, sp,/{exit 1} {prev=0}' "$ir_file.o$ol.s"; then :; else
      echo "Found post-bl/blr callee-pop sub sp in AArch64 -O$ol output for $ir_file!" >&2
      exit 1
    fi
  done
done
echo "AArch64 -O0/-O2/-O3 emitted stub & bridge codegen checks passed!"
echo "All Milestone I3 cross-tier interop tests passed!"
