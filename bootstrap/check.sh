#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
source bootstrap/pins
: "${STAG_ROOT:?Set STAG_ROOT to a built Stag checkout}"
root=$(cd "$STAG_ROOT" && pwd)
test "$(git -C "$root" rev-parse HEAD)" = "$stag"
git -C "$root" diff --quiet HEAD --
exe=$root/_build/default/bin/stag_build/main.exe
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
if [[ -n ${SINK_ROOT:-} ]]; then
  git -C "$SINK_ROOT" archive "$sink" sink | tar -x -C "$out"
  diff -ru "$out/sink" vendor/sink
fi
"$exe" compile --target=js probe -o "$out/a.mjs"
"$exe" compile --target=js probe -o "$out/b.mjs"
cmp "$out/a.mjs" "$out/b.mjs"
printf 'console.log(42)\n' > "$out/input"
test "$(node "$out/a.mjs" "$out/input" "$out/output.mjs")" = 3
cmp "$out/input" "$out/output.mjs"
test "$(node "$out/output.mjs")" = 42
echo 'JS node, reproducible emission, arguments and file I/O passed'
