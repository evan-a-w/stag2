#!/usr/bin/env bash
# Compile against the real Session interface. An isolated guest without
# Session would reject even valid entry points and give a false positive.
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d backends/native_live_test/boundaryXXXXXX)
trap 'rm -rf "$work"' EXIT
echo '(executable (name boundary_client) (libraries session))' > "$work/stag"
compile() {
  printf 'let _ = %s\n' "$1" > "$work/main.stag"
  bootstrap/node _build/stag2_build.mjs compile --target=js -o "$work/main.mjs" boundary_client
}
compile Session.Expression.instance
if compile Session.Expression.register_native_provider > "$work/log" 2>&1; then
  echo 'Unexpected public provider registration' >&2
  exit 1
fi
grep -F 'main.stag:1:' "$work/log" | grep -F 'unbound-value'
