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

if [[ "$(uname -s)" == "Darwin" ]]; then
  export_flags=()
  shared_flags=(-dynamiclib -undefined dynamic_lookup)
  so_ext=dylib
else
  export_flags=(-rdynamic)
  shared_flags=(-shared -fPIC)
  so_ext=so
fi

# Linux kernels with high-entropy ASLR (mmap_rnd_bits=32) can collide with
# LLVM ASan's shadow mapping before main(); disable ASLR for ASan runs when
# setarch is available and permitted.
if [[ "$(uname -s)" == "Linux" ]] && command -v setarch >/dev/null 2>&1 &&
   setarch "$(uname -m)" -R true >/dev/null 2>&1; then
  asan_run() { setarch "$(uname -m)" -R "$@"; }
else
  asan_run() { "$@"; }
fi

echo "=== Building libstag_vm.a (pure C11, zero LLVM) ==="
bash backends/native/vm/build.sh "$work"
test -r "$work/libstag_vm.a"

echo "=== Running C11 unit & stress tests (-O2 & ASan+UBSan, STAG_GC_DEBUG=0/1) ==="
"$cc" -std=c11 -Wall -Wextra -Werror -O2 \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/vm \
  backends/native/vm/test_vm.c "$work/libstag_vm.a" "$STAG2_RUNTIME_A" \
  -pthread -lm -ldl -o "$work/test_vm_O2"

"$cc" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/vm \
  backends/native/vm/stag_vm.c backends/native/vm/stag_vm_abi.S backends/native/vm/test_vm.c "$STAG2_RUNTIME_A" \
  -pthread -lm -ldl -o "$work/test_vm_asan"

for dbg in 0 1; do
  echo "--- test_vm -O2 STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_vm_O2"
  echo "--- test_vm ASan+UBSan STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg asan_run "$work/test_vm_asan"
done

echo "=== Building standalone VM runners (-O2 & ASan+UBSan) ==="
"$cc" -std=c11 -Wall -Wextra -Werror -O2 "${export_flags[@]}" \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/vm \
  backends/native/vm/vm_runner.c "$work/libstag_vm.a" "$STAG2_RUNTIME_A" \
  -pthread -lm -ldl -o "$work/vm_runner"

"$cc" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer "${export_flags[@]}" \
  -Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/vm \
  backends/native/vm/stag_vm.c backends/native/vm/stag_vm_abi.S backends/native/vm/vm_runner.c "$STAG2_RUNTIME_A" \
  -pthread -lm -ldl -o "$work/vm_runner_asan"

echo "=== Compiling native_mono_gen & generating VM bytecode corpus ==="
stag_tool "$STAG2_BUILD" compile --target=js -o "$work/gen.mjs" native_mono_gen

vm_batch=()
normal_cases=()
for input in backends/native_mono_test/cases/*.stag.in \
             backends/js_test/stag2/local_exceptions.stag.in; do
  name=$(basename "$input" .stag.in)
  cp "$input" "$work/main.stag"
  stag_tool "$STAG2" compile --target=js -o "$work/$name.mjs" "$work/main.stag"
  bootstrap/node "$work/$name.mjs" "$work/file" payload > "$work/$name.expected" 2>"$work/$name.expected.err"
  normal_cases+=("$name")
  vm_batch+=("$input" "$work/$name.plain.svm" "$work/$name.opt.svm")
done

uncaught_cases=()
for input in backends/native_mono_test/cases/uncaught/*.stag.in; do
  name="uncaught_$(basename "$input" .stag.in)"
  cp "$input" "$work/main.stag"
  stag_tool "$STAG2" compile --target=js -o "$work/$name.mjs" "$work/main.stag"
  status=0
  bootstrap/node --input-type=module -e '
    try { await import(process.argv[1]) }
    catch (err) {
      if (!err.value) throw err
      console.error(err.message)
      process.exitCode = 1
    }' "$work/$name.mjs" > "$work/$name.expected" 2>"$work/$name.expected.err" || status=$?
  test "$status" = 1
  uncaught_cases+=("$name")
  vm_batch+=("$input" "$work/$name.plain.svm" "$work/$name.opt.svm")
done

# Include C FFI differential case
vm_batch+=("backends/native_mono_test/ffi.stag.in" "$work/ffi.plain.svm" "$work/ffi.opt.svm")

bootstrap/node "$work/gen.mjs" --vm-batch "${vm_batch[@]}"
bootstrap/node "$work/gen.mjs" --vm-cycle "$work/cycle.svm" "$work/mutual.svm"

echo "=== Running cyclic global init checks on Tier-0 VM ==="
for cyc in "$work/cycle.svm" "$work/mutual.svm"; do
  status=0
  STAG_GC_DEBUG=1 "$work/vm_runner" "$cyc" 2>"$work/err" || status=$?
  test "$status" = 1
  grep -Fxq 'Cyclic global initialization' "$work/err"
done

echo "=== Running full differential suite (${#normal_cases[@]} normal + ${#uncaught_cases[@]} uncaught cases) ==="
runs=0
for name in "${normal_cases[@]}"; do
  for variant in plain opt; do
    for dbg in 0 1; do
      STAG_GC_DEBUG=$dbg "$work/vm_runner" "$work/$name.$variant.svm" "$work/file" payload \
        > "$work/actual.out" 2>"$work/actual.err"
      cmp "$work/$name.expected" "$work/actual.out"
      cmp "$work/$name.expected.err" "$work/actual.err"
      ((runs += 1))
    done
  done
done

for name in "${uncaught_cases[@]}"; do
  for variant in plain opt; do
    for dbg in 0 1; do
      status=0
      STAG_GC_DEBUG=$dbg "$work/vm_runner" "$work/$name.$variant.svm" \
        > "$work/actual.out" 2>"$work/actual.err" || status=$?
      test "$status" = 1
      cmp "$work/$name.expected" "$work/actual.out"
      cmp "$work/$name.expected.err" "$work/actual.err"
      ((runs += 1))
    done
  done
done

echo "=== Running C FFI differential check on Tier-0 VM (-O2 & ASan+UBSan) ==="
"$cc" -std=c11 -O2 "${shared_flags[@]}" -Ibackends/native/include \
  backends/native_mono_test/ffi.c -o "$work/libffi_test.$so_ext"
printf '42Bthirdsecond\n42424242424242424210653532164607182418800017408' > "$work/ffi.expected"
for variant in plain opt; do
  for dbg in 0 1; do
    STAG_GC_DEBUG=$dbg "$work/vm_runner" --dlopen "$work/libffi_test.$so_ext" "$work/ffi.$variant.svm" \
      > "$work/actual.out"
    cmp "$work/ffi.expected" "$work/actual.out"
    ((runs += 1))
  done
  STAG_GC_DEBUG=1 asan_run "$work/vm_runner_asan" --dlopen "$work/libffi_test.$so_ext" "$work/ffi.$variant.svm" \
    > "$work/actual.out"
  cmp "$work/ffi.expected" "$work/actual.out"
  ((runs += 1))
done

echo "=== Running ASan+UBSan on GC, coroutine, exception, closure & region cases ==="
asan_cases=(arrays closures regions exn_handlers local_exceptions dictionary_region places snapshots)
for input in backends/native_mono_test/cases/coro_*.stag.in; do
  asan_cases+=("$(basename "$input" .stag.in)")
done
for name in "${asan_cases[@]}"; do
  for variant in plain opt; do
    STAG_GC_DEBUG=1 asan_run "$work/vm_runner_asan" "$work/$name.$variant.svm" "$work/file" payload \
      > "$work/actual.out" 2>"$work/actual.err"
    cmp "$work/$name.expected" "$work/actual.out"
    cmp "$work/$name.expected.err" "$work/actual.err"
    ((runs += 1))
  done
done

echo "All Tier-0 C11 VM tests and differential checks passed ($runs differential runs)!"
