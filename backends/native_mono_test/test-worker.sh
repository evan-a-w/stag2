#!/usr/bin/env bash
# Exercise the compiler-owned runtime separately from guest and user inputs.
set -euo pipefail
source "$(dirname "$0")/../../bootstrap/native-tools.sh"
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
jit="$STAG2_JIT"
runtime=(--runtime-bitcode "$STAG2_RUNTIME_BC")
reject() {
    local message=$1
    shift
    if "$jit" "$@" >"$d/stdout" 2>"$d/stderr"; then
        echo "unexpected success: $*" >&2
        exit 1
    fi
    grep -Fq -- "$message" "$d/stderr" || { cat "$d/stderr" >&2; exit 1; }
}
for flag in --unknown -O4; do
    reject 'usage: stag-jit' --exec "$flag" dummy.ll
    reject 'usage: stag-jit' "$flag" --no-runtime dummy.ll
done
reject 'usage: stag-jit' "${runtime[@]}" --no-runtime dummy.ll
reject 'usage: stag-jit' "${runtime[@]}" "${runtime[@]}" dummy.ll
reject 'usage: stag-jit' --runtime-bitcode
reject 'usage: stag-jit' --no-runtime "${runtime[@]}" dummy.ll
reject 'usage: stag-jit' --exec --runtime-bitcode
reject 'usage: stag-jit' "${runtime[@]}"

# Without a runtime the worker itself must provide stdout.
cat > "$d/output.ll" <<'EOF'
@msg = private constant [8 x i8] c"fallback"
declare i32 @stag_output(i32, ptr, i64, i32)
define i32 @main(i32 %argc, ptr %argv) {
  %status = call i32 @stag_output(i32 1, ptr @msg, i64 8, i32 1)
  ret i32 %status
}
EOF
"$jit" --quiet --no-runtime "$d/output.ll" > "$d/stdout"
printf 'fallback\n' > "$d/expected"
cmp "$d/expected" "$d/stdout"

# A callback alias is a named global, but not an LLVM Function.
cat > "$d/callback.ll" <<'EOF'
define void @init() { ret void }
@stag_test_init = alias void (), ptr @init
define i32 @main(i32 %argc, ptr %argv) {
  call void @stag_test_init()
  ret i32 0
}
EOF
reject 'stag_test_init requires an isolated executable' --exec "$d/callback.ll"

echo 'define i32 @main(i32 %argc, ptr %argv) { ret i32 0 }' > "$d/main.ll"
for symbol in exit stag_rt_exit; do
    if [[ $symbol == exit ]]; then
        call='exit(0);'
        indirect='void (*volatile stop)(int) = exit; stop(0);'
    else
        call='stag_rt_exit(NULL, 0);'
        indirect='void (*volatile stop)(stag_rt_t *, int64_t) = stag_rt_exit; stop(NULL, 0);'
    fi
    cat > "$d/input.c" <<EOF
#include "stag_rt.h"
#include <stdlib.h>
void user_function(void) { $call }
#ifdef GUEST
int main(int argc, char **argv) { user_function(); return 0; }
#endif
EOF
    flags=(-std=c11 -O2 -Ibackends/native/include -Ibackends/native/runtime -emit-llvm)
    "$STAG2_CLANG" "${flags[@]}" -DGUEST -S "$d/input.c" -o "$d/guest.ll"
    "$STAG2_CLANG" "${flags[@]}" -c "$d/input.c" -o "$d/user.bc"
    reject "$d/guest.ll: $symbol requires --exec" "${runtime[@]}" "$d/guest.ll"
    reject "$d/user.bc: $symbol requires --exec" --bitcode "$d/user.bc" "${runtime[@]}" "$d/main.ll"
    "$jit" --exec "${runtime[@]}" "$d/guest.ll"

    cat > "$d/indirect.c" <<EOF
#include "stag_rt.h"
#include <stdlib.h>
int main(int argc, char **argv) { $indirect return 0; }
EOF
    "$STAG2_CLANG" "${flags[@]}" -S "$d/indirect.c" -o "$d/indirect.ll"
    reject "$d/indirect.ll: $symbol requires --exec" "${runtime[@]}" "$d/indirect.ll"
done
echo 'Worker argument and batch exit checks passed'
