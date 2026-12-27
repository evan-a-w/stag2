#!/usr/bin/env bash
set -euo pipefail
seed_arg=${1:-}
if [[ -n $seed_arg ]]; then
  seed=$(cd "$(dirname "$seed_arg")" && pwd)/$(basename "$seed_arg")
fi
cd "$(dirname "$0")/.."
host=$PWD/bootstrap/node
target=$PWD/bootstrap/seed/stag2_build.mjs
seed=${seed:-$target}

seed_dir=$(dirname "$target")
mkdir -p "$seed_dir"

out=
verify1=
verify2=
trap 'rm -rf "$out" "$verify1" "$verify2"' EXIT

out=$(mktemp -d)
verify1=$(mktemp "$seed_dir/.seed-next.XXXXXX.mjs")
verify2=$(mktemp "$seed_dir/.seed-repro.XXXXXX.mjs")

STAG_CACHE=0 "$host" "$seed" compile --target=js -o "$out/gen1.mjs" stag2_build
STAG_CACHE=0 "$host" "$out/gen1.mjs" compile --target=js -o "$out/gen2.mjs" stag2_build
if cmp -s "$out/gen1.mjs" "$out/gen2.mjs"; then
  fixed="$out/gen2.mjs"
else
  STAG_CACHE=0 "$host" "$out/gen2.mjs" compile --target=js -o "$out/gen3.mjs" stag2_build
  cmp "$out/gen2.mjs" "$out/gen3.mjs"
  fixed="$out/gen3.mjs"
fi

STAG_CACHE=0 "$host" "$fixed" compile --target=js -o "$verify1" stag2_build
STAG_CACHE=0 "$host" "$verify1" compile --target=js -o "$verify2" stag2_build
cmp "$verify1" "$verify2"
grep -Fq '"../../cli/host/node/platform.mjs"' "$verify1"
grep -Fq '"../../stag-stdlib/parallel/node/parallel_node.mjs"' "$verify1"

chmod 644 "$verify1"
mv "$verify1" "$target"
echo "Updated bootstrap/seed/stag2_build.mjs ($(wc -c < "$target") bytes, fixed-point self-reproduction verified)"
