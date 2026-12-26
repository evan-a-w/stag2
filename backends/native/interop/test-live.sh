#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/../../.."
ulimit -c 0
exec </dev/null

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cc=${CC:-clang}
cxx=${CXX:-clang++}
orc_ext=$(uname -s | grep -q Darwin && echo dylib || echo so)

if [[ "$(uname -s)" == "Linux" ]] && command -v setarch >/dev/null 2>&1 &&
   setarch "$(uname -m)" -R true >/dev/null 2>&1; then
  san_run() { setarch "$(uname -m)" -R "$@"; }
else
  san_run() { "$@"; }
fi

if [[ "$(uname -s)" == "Linux" ]]; then
  asan_label="ASan+UBSan+LSan"
  asan_opts="detect_leaks=1:halt_on_error=1"
else
  asan_label="ASan+UBSan"
  asan_opts="halt_on_error=1"
fi

bash backends/native/runtime/build.sh "$work"
bash backends/native/vm/build.sh "$work"
bash backends/native/interop/build.sh "$work"
bash backends/native/jit/build-orc.sh "$work/libstag_orc.$orc_ext"

# Verify libstag_orc has zero direct dependency on libstag_rt symbols.
if nm -D "$work/libstag_orc.$orc_ext" 2>/dev/null | grep -Eq ' [TU] stag_rt_'; then
  echo "FAIL: libstag_orc.$orc_ext must not link or reference stag_rt_* directly" >&2
  exit 1
fi

inc=(-Ibackends/native/include -Ibackends/native/runtime -Ibackends/native/vm -Ibackends/native/jit -Ibackends/native/interop)
llvm_cxxflags=($(llvm-config --cxxflags))
llvm_inc=$(llvm-config --includedir)
llvm_link=($(llvm-config --ldflags --libs orcjit native irreader passes --system-libs))

# Load the actual VM and interop archives inside the batch worker. AOT
# linking alone cannot detect relocations unsupported by JITLink.
bash backends/native/jit/build.sh "$work/stag-jit"
cat > "$work/live_worker.c" <<'C'
#include "stag_rt.h"
#include "stag_live.h"
#include "stag_vm.h"
int main(int argc, char **argv) {
    stag_rt_t *rt = stag_rt_init();
    int failed = stag_vm_is_executing() || stag_live_host_table_create(1) <= 0;
    stag_rt_destroy(rt);
    return failed || stag_vm_is_executing();
}
C
"${STAG2_CLANG:-clang}" "${inc[@]}" -S -emit-llvm "$work/live_worker.c" -o "$work/live_worker.ll"
"$work/stag-jit" --quiet --runtime-bitcode "$work/stag_rt.bc" \
  --archive "$work/libstag_interop.a" --archive "$work/libstag_vm.a" \
  --library "$work/libstag_orc.$orc_ext" "$work/live_worker.ll" "$work/live_worker.ll"

# -O0 build against shared libstag_orc
"$cc" -std=c11 -Wall -Wextra -Werror -O0 -pthread -Wp,-U_FORTIFY_SOURCE "${inc[@]}" \
  backends/native/interop/test_live.c \
  -L"$work" -Wl,-rpath,"$work" \
  -lstag_interop -lstag_vm -lstag_orc "$work/libstag_rt.a" -lpthread -lm -ldl \
  -o "$work/test_live_O0"

# -O2 build against shared libstag_orc
"$cc" -std=c11 -Wall -Wextra -Werror -O2 -pthread "${inc[@]}" \
  backends/native/interop/test_live.c \
  -L"$work" -Wl,-rpath,"$work" \
  -lstag_interop -lstag_vm -lstag_orc "$work/libstag_rt.a" -lpthread -lm -ldl \
  -o "$work/test_live_O2"

# ASan+UBSan(+LSan on Linux) instrumented build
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
  -c backends/native/interop/stag_live.c -o "$work/stag_live.asan.o"
"$cc" -std=c11 -Wall -Wextra -Werror "${asan_flags[@]}" "${inc[@]}" \
  -c backends/native/interop/test_live.c -o "$work/test_live.asan.o"
"$cxx" "${llvm_cxxflags[@]}" -isystem "$llvm_inc" -std=c++17 -Wall -Wextra -Werror "${asan_flags[@]}" \
  -DSTAG_ORC_NO_DEFAULT_CREATE "${inc[@]}" \
  -c backends/native/jit/stag_orc.cpp -o "$work/stag_orc.asan.o"
"$cxx" "${asan_flags[@]}" \
  "$work/test_live.asan.o" "$work/stag_live.asan.o" "$work/stag_bg_jit.asan.o" \
  "$work/stag_interop.asan.o" "$work/stag_orc.asan.o" \
  "$work/stag_vm.asan.o" "$work/stag_vm_abi.asan.o" \
  "$work/libstag_rt.a" -lm -ldl "${llvm_link[@]}" \
  -o "$work/test_live_asan"

for dbg in 0 1; do
  echo "--- -O0, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_live_O0"
  echo "--- -O2, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg "$work/test_live_O2"
  echo "--- ${asan_label}, STAG_GC_DEBUG=$dbg ---"
  STAG_GC_DEBUG=$dbg ASAN_OPTIONS="$asan_opts" \
    UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    san_run "$work/test_live_asan"
done

echo "test-live.sh passed (-O0/-O2/${asan_label}, shared libstag_orc.$orc_ext, STAG_GC_DEBUG=0/1)!"
