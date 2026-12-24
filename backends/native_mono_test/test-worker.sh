#!/usr/bin/env bash
# Exercise the compiler-owned runtime separately from guest and user inputs.
set -euo pipefail
cd "$(dirname "$0")/../.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
jit=_build/stag-jit
runtime=(--runtime-bitcode _build/stag_rt.bc)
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

echo 'define i32 @main(i32 %argc, ptr %argv) { ret i32 0 }' > "$d/main.ll"
for symbol in exit stag_rt_exit; do
    if [[ $symbol == exit ]]; then
        call='exit(0);'
    else
        call='stag_rt_exit(NULL, 0);'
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
    clang "${flags[@]}" -DGUEST -S "$d/input.c" -o "$d/guest.ll"
    clang "${flags[@]}" -c "$d/input.c" -o "$d/user.bc"
    reject "$d/guest.ll: $symbol requires --exec" "${runtime[@]}" "$d/guest.ll"
    reject "$d/user.bc: $symbol requires --exec" --bitcode "$d/user.bc" "${runtime[@]}" "$d/main.ll"
    "$jit" --exec "${runtime[@]}" "$d/guest.ll"
done
echo 'Worker argument and batch exit checks passed'
