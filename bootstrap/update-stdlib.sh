#!/usr/bin/env bash
set -euo pipefail
root=$(cd "${STDLIB_ROOT:?Set STDLIB_ROOT to the stag-stdlib checkout}" && pwd)
cd "$(dirname "$0")/.."
source bootstrap/pins
revision=$(git -C "$root" rev-parse --verify --end-of-options "${1:?Expected a stag-stdlib revision}^{commit}")
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

git -C "$root" archive "$stdlib" stdlib | tar -x -C "$out"
compare_tree() {
  git -c core.fileMode=true diff --no-index --exit-code --no-ext-diff --no-textconv "$1" vendor/stdlib
}
compare_tree "$out/stdlib"
git -C "$root" diff --binary --no-renames --src-prefix=a/ --dst-prefix=b/ --no-ext-diff --no-textconv "$stdlib:stdlib" "$revision:stdlib" > "$out/changes"
if [[ -s "$out/changes" ]]; then
  git apply --whitespace=nowarn --directory=vendor/stdlib "$out/changes"
fi
mkdir "$out/target"
git -C "$root" archive "$revision" stdlib | tar -x -C "$out/target"
compare_tree "$out/target/stdlib"
printf '# Optional reference-only pin for harness/compatibility & harness/bench\nstag=%s\n# Vendored library pins\nsink=%s\nstdlib=%s\n' "$stag" "$sink" "$revision" > bootstrap/pins
python3 -B bootstrap/update-stdlib.py
