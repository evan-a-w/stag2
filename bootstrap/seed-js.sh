#!/usr/bin/env bash
# Temporary bridge for the seed predating (select ...). Expose the Node
# implementation as an ordinary unit, keeping imports rooted in the checkout.
set -euo pipefail
root=$PWD
view=$(mktemp -d)
trap 'rm -rf "$view"' EXIT
case "$1" in /*) out=$1 ;; *) out=$root/$1 ;; esac
ln -s "$root/stag-project" "$view/stag-project"
find frontend backends build_system cli sink/sink stag-stdlib \
  -type d \( -name '_*' -o -name '.*' -o -path cli/host/node -o -path cli/host/posix \) -prune -o \
  -type f \( -name stag -o -name '*.stag' -o -name '*.stagi' \) -print0 > "$view/files"
while IFS= read -r -d '' file; do
  [[ $file != cli/host/stag ]] || continue
  mkdir -p "$view/${file%/*}"
  ln -s "$root/$file" "$view/$file"
done < "$view/files"
ln -s "$root/cli/host/node/platform.stag" "$view/cli/host/platform.stag"
printf '(library (name host) (libraries source serialization) (js_externals platform.mjs))\n' > "$view/cli/host/stag"
ln -s "$root/cli/host/node/platform.mjs" "$view/cli/host/platform.mjs"
export STAG_CACHE_DIR=${STAG_CACHE_DIR:-"$root/_stag/cache"}
cd "$view"
"$root/bootstrap/node" "$root/bootstrap/seed/stag2_build.mjs" compile --target=js -o "$out" "$2"
