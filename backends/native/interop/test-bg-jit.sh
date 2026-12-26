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
  san_run() { setarch "$(uname -m)" -R "$@"; }
else
  san_run() { "$@"; }
fi

if [[ "$(uname -s)" == "Linux" ]]; then
  asan_label="ASan+UBSan+LSan"
else
  asan_label="ASan+UBSan"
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

echo "=== Compiling test_bg_jit (-O0, -O2, ASan+UBSan, and TSan) ==="
"$cxx" "${llvm_cxxflags[@]}" -isystem "$llvm_inc" -std=c++17 -Wall -Wextra -Werror -O2 "${inc[@]}" \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.O2.o"

"$cc" -std=c11 -Wall -Wextra -Werror -O0 -pthread -Wp,-U_FORTIFY_SOURCE "${inc[@]}" \
  -c backends/native/interop/stag_interop.c -o "$work/stag_interop.O0.o"
"$cc" -std=c11 -Wall -Wextra -Werror -O0 -pthread -Wp,-U_FORTIFY_SOURCE "${inc[@]}" \
  -c backends/native/interop/stag_bg_jit.c -o "$work/stag_bg_jit.O0.o"
"$cc" -std=c11 -Wall -Wextra -Werror -O0 -pthread -Wp,-U_FORTIFY_SOURCE "${inc[@]}" \
  -c backends/native/interop/test_bg_jit.c -o "$work/test_bg_jit.O0.o"
"$cxx" -O0 -pthread "$work/test_bg_jit.O0.o" "$work/stag_interop.O0.o" "$work/stag_bg_jit.O0.o" \
  "$work/stag_orc.O2.o" "$work/libstag_vm.a" "$STAG2_RUNTIME_A" -lm -ldl "${llvm_link[@]}" \
  -o "$work/test_bg_jit_O0"

"$cc" -std=c11 -Wall -Wextra -Werror -O2 -pthread "${inc[@]}" \
  -c backends/native/interop/test_bg_jit.c -o "$work/test_bg_jit.O2.o"
"$cxx" -O2 -pthread "$work/test_bg_jit.O2.o" "$work/libstag_interop.a" \
  "$work/stag_orc.O2.o" "$work/libstag_vm.a" "$STAG2_RUNTIME_A" -lm -ldl "${llvm_link[@]}" \
  -o "$work/test_bg_jit_O2"

asan_flags=(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -pthread)
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/vm/stag_vm.c -o "$work/stag_vm.asan.o"
"$cc" -Wall -Wextra -Werror "${asan_flags[@]}" -fPIC \
  -c backends/native/vm/stag_vm_abi.S -o "$work/stag_vm_abi.asan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/stag_interop.c -o "$work/stag_interop.asan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/stag_bg_jit.c -o "$work/stag_bg_jit.asan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/test_bg_jit.c -o "$work/test_bg_jit.asan.o"
"$cxx" "${llvm_cxxflags[@]}" -isystem "$llvm_inc" -std=c++17 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.asan.o"
"$cxx" "${asan_flags[@]}" \
  "$work/test_bg_jit.asan.o" "$work/stag_interop.asan.o" "$work/stag_bg_jit.asan.o" \
  "$work/stag_orc.asan.o" "$work/stag_vm.asan.o" "$work/stag_vm_abi.asan.o" \
  "$STAG2_RUNTIME_A" -lm -ldl "${llvm_link[@]}" -o "$work/test_bg_jit_asan"

tsan_flags=(-O1 -g -fsanitize=thread -fno-omit-frame-pointer -pthread)
"$cc" -std=c11 -Wall -Wextra -Werror "${tsan_flags[@]}" "${inc[@]}" \
  -c backends/native/vm/stag_vm.c -o "$work/stag_vm.tsan.o"
"$cc" -Wall -Wextra -Werror "${tsan_flags[@]}" -fPIC \
  -c backends/native/vm/stag_vm_abi.S -o "$work/stag_vm_abi.tsan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${tsan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/stag_interop.c -o "$work/stag_interop.tsan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${tsan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/stag_bg_jit.c -o "$work/stag_bg_jit.tsan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${tsan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/test_bg_jit.c -o "$work/test_bg_jit.tsan.o"
"$cxx" "${llvm_cxxflags[@]}" -isystem "$llvm_inc" -std=c++17 -Wall -Wextra -Werror "${tsan_flags[@]}" "${inc[@]}" \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.tsan.o"
"$cxx" "${tsan_flags[@]}" \
  "$work/test_bg_jit.tsan.o" "$work/stag_interop.tsan.o" "$work/stag_bg_jit.tsan.o" \
  "$work/stag_orc.tsan.o" "$work/stag_vm.tsan.o" "$work/stag_vm_abi.tsan.o" \
  "$STAG2_RUNTIME_A" -lm -ldl "${llvm_link[@]}" -o "$work/test_bg_jit_tsan"

echo "=== Running C11 Background ORC JIT unit & stress suite ==="
for dbg in 0 1; do
  echo "--- -O0, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_bg_jit_O0"
  echo "--- -O2, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_bg_jit_O2"
  echo "--- ${asan_label}, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg san_run "$work/test_bg_jit_asan"
done

echo "--- ThreadSanitizer (unit & concurrency stress) ---"
TSAN_OPTIONS="halt_on_error=1" san_run "$work/test_bg_jit_tsan"

echo "=== Running Real Stag Mid-Execution Live Concurrent Tier-Up Suite ==="
cat > "$work/bg_prog.stag" <<'STAG'
external bg_step_hook : int -> int = "bg_step_hook"

exception Bg_exn of int * string

type state_box = {
  tag : string;
  count : int;
  total : int;
}

let check msg ok = match ok with true -> () | false -> raise (Failure msg)

let make_box iter total =
  {
    tag = String.append "iter:" (Int.to_string iter);
    count = iter;
    total = total;
  }

let make_step_clo base tag =
  let prefix = String.append tag "#" in
  fun x ->
    let s = String.append prefix (Int.to_string (Int.add base x)) in
    Int.add (String.length s) (Int.add base x)

let g_state = Ptr.make (make_box 0 0)
let g_clo = Ptr.make (make_step_clo 3 "init")

let maybe_raise n =
  match Int.equal (Int.rem n 7) 0 with
  | true -> raise (Bg_exn (n, String.append "ex:" (Int.to_string n)))
  | false -> Int.add n 1

let catch_work n =
  match maybe_raise n with
  | v -> v
  | exception Bg_exn (k, s) -> Int.add k (String.length s)

let step_val r =
  match r with
  | Yield v -> v
  | Return v -> v

let coro_worker seed = fun (x : int) =>
  let a = yield (Int.add seed x) in
  let b = yield (Int.add seed a) in
  Int.add a b

let run_coro_once n =
  let mut co = coro_worker n in
  let v1 = step_val (resume (&co) 10) in
  let mut co2 = copy co in
  let v2 = step_val (resume (&co) 5) in
  let v3 = step_val (resume (&co) 9) in
  let v4 = step_val (resume (&co2) 11) in
  let v5 = step_val (resume (&co2) 13) in
  free co;
  free co2;
  Int.add v1 (Int.add v2 (Int.add v3 (Int.add v4 v5)))

let step_work iter acc =
  let prev = g_state.* in
  let clo_v = g_clo.* (Int.rem iter 11) in
  let exn_v = catch_work iter in
  let cor_v =
    match Int.equal (Int.rem iter 25) 0 with
    | true -> run_coro_once iter
    | false -> 0
  in
  let delta = Int.add clo_v (Int.add exn_v cor_v) in
  let next_acc = Int.add acc (Int.add delta (String.length prev.tag)) in
  g_state.* <- make_box iter next_acc;
  (match Int.equal (Int.rem iter 100) 0 with
   | true -> g_clo.* <- make_step_clo (Int.rem iter 17) (String.append "c" (Int.to_string iter))
   | false -> ());
  next_acc

let hot_loop iter limit acc =
  match Int.gt iter limit with
  | true -> acc
  | false ->
    let _ = bg_step_hook iter in
    let acc2 = step_work iter acc in
    hot_loop (Int.add iter 1) limit acc2

(* Coroutine created BEFORE tier-up and resumed AFTER tier-up! *)
let long_coro start = fun (x : int) =>
  let a = yield (Int.add start x) in
  let b = yield (Int.add start a) in
  Int.add a (Int.mul b 2)

let run_suite (_ : unit) =
  let mut co = long_coro 50 in
  let v1 = step_val (resume (&co) 1) in
  check "long_coro s1" (Int.equal v1 51);
  let total = hot_loop 1 1000 0 in
  let v2 = step_val (resume (&co) 7) in
  check "long_coro s2" (Int.equal v2 57);
  let v3 = step_val (resume (&co) 9) in
  check "long_coro s3" (Int.equal v3 25);
  free co;
  let final_box = g_state.* in
  check "final count" (Int.equal final_box.count 1000);
  check "final total" (Int.equal final_box.total total);
  check "final tag" (String.equal final_box.tag "iter:1000");
  print_endline (Int.to_string total);
  print_endline (Int.to_string (g_clo.* 5));
  print_endline (Int.to_string (Int.add v1 (Int.add v2 v3)))

let _ = run_suite ()
STAG

stag_tool "$STAG2_BUILD" compile --target=js -o "$work/gen.mjs" native_mono_gen
bootstrap/node "$work/gen.mjs" --vm-plain "$work/bg_prog.stag" "$work/bg.plain.svm"
bootstrap/node "$work/gen.mjs" --vm "$work/bg_prog.stag" "$work/bg.opt.svm"
bootstrap/node "$work/gen.mjs" --tiered-module-plain stag_i4_mod "$work/bg_prog.stag" "$work/bg.plain.ll"
bootstrap/node "$work/gen.mjs" --tiered-module stag_i4_mod "$work/bg_prog.stag" "$work/bg.opt.ll"

# Capture reference expected output from pure Tier-0 VM (zero JIT) so all live
# concurrent background tier-up runs are cross-checked against pure Tier-0!
"$work/test_bg_jit_O2" --vm-only "$work/bg.plain.svm" > "$work/expected.out"
test -s "$work/expected.out"
echo "Pure Tier-0 VM reference output:"
cat "$work/expected.out"

real_runs=0
for variant in plain opt; do
  for mode in --real-stag --real-stag-threshold; do
    for dbg in 0 1; do
      STAG_GC_DEBUG=$dbg "$work/test_bg_jit_O0" "$mode" 0 \
        "$work/bg.$variant.svm" "$work/bg.$variant.ll" stag_i4_mod > "$work/actual.out"
      cmp "$work/expected.out" "$work/actual.out"
      ((real_runs += 1))

      STAG_GC_DEBUG=$dbg "$work/test_bg_jit_O2" "$mode" 2 \
        "$work/bg.$variant.svm" "$work/bg.$variant.ll" stag_i4_mod > "$work/actual.out"
      cmp "$work/expected.out" "$work/actual.out"
      ((real_runs += 1))
    done

    STAG_GC_DEBUG=1 san_run "$work/test_bg_jit_asan" "$mode" 2 \
      "$work/bg.$variant.svm" "$work/bg.$variant.ll" stag_i4_mod > "$work/actual.out"
    cmp "$work/expected.out" "$work/actual.out"
    ((real_runs += 1))
  done
done

echo "--- ThreadSanitizer (Real Stag mid-execution live concurrent tier-up) ---"
TSAN_OPTIONS="halt_on_error=1" san_run "$work/test_bg_jit_tsan" --real-stag 2 \
  "$work/bg.opt.svm" "$work/bg.opt.ll" stag_i4_mod > "$work/actual.out"
cmp "$work/expected.out" "$work/actual.out"
((real_runs += 1))

TSAN_OPTIONS="halt_on_error=1" san_run "$work/test_bg_jit_tsan" --real-stag-threshold 2 \
  "$work/bg.opt.svm" "$work/bg.opt.ll" stag_i4_mod > "$work/actual.out"
cmp "$work/expected.out" "$work/actual.out"
((real_runs += 1))

echo "All Milestone I4 background ORC JIT tests passed ($real_runs real-Stag runs + unit/stress + ${asan_label} + TSan)!"
