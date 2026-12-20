#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
host=$PWD/bootstrap/node
seed=${1:-bootstrap/seed/stag2_build.mjs}

out=$(mktemp -d)
mkdir -p _build
verify1=$(mktemp -d _build/seed-next.XXXXXX)
verify2=$(mktemp -d _build/seed-repro.XXXXXX)
trap 'rm -rf "$out" "$verify1" "$verify2"' EXIT

STAG_CACHE=0 "$host" "$seed" compile --target=js -o "$out/gen1.mjs" stag2_build
STAG_CACHE=0 "$host" "$out/gen1.mjs" compile --target=js -o "$out/gen2.mjs" stag2_build
if cmp -s "$out/gen1.mjs" "$out/gen2.mjs"; then
  fixed="$out/gen2.mjs"
else
  STAG_CACHE=0 "$host" "$out/gen2.mjs" compile --target=js -o "$out/gen3.mjs" stag2_build
  cmp "$out/gen2.mjs" "$out/gen3.mjs"
  fixed="$out/gen3.mjs"
fi

STAG_CACHE=0 "$host" "$fixed" compile --target=js -o "$verify1/stag2_build.mjs" stag2_build
STAG_CACHE=0 "$host" "$verify1/stag2_build.mjs" compile --target=js -o "$verify2/stag2_build.mjs" stag2_build
cmp "$verify1/stag2_build.mjs" "$verify2/stag2_build.mjs"

mkdir -p bootstrap/seed
mv "$verify1/stag2_build.mjs" bootstrap/seed/stag2_build.mjs
echo "Updated bootstrap/seed/stag2_build.mjs ($(wc -c < bootstrap/seed/stag2_build.mjs) bytes, fixed-point self-reproduction verified)"
