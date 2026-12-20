#!/usr/bin/env bash
set -euo pipefail
root=$(cd "${SINK_ROOT:?Set SINK_ROOT to the Sink checkout}" && pwd)
cd "$(dirname "$0")/.."
source bootstrap/pins
revision=$(git -C "$root" rev-parse --verify --end-of-options "${1:?Expected a Sink revision}^{commit}")
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

git -C "$root" archive "$sink" sink | tar -x -C "$out"
compare_tree() {
  git -c core.fileMode=true diff --no-index --exit-code --no-ext-diff --no-textconv "$1" vendor/sink
}
compare_tree "$out/sink"
git -C "$root" diff --binary --no-renames --src-prefix=a/ --dst-prefix=b/ --no-ext-diff --no-textconv "$sink:sink" "$revision:sink" > "$out/changes"
if [[ -s "$out/changes" ]]; then
  git apply --whitespace=nowarn --directory=vendor/sink "$out/changes"
fi
mkdir "$out/target"
git -C "$root" archive "$revision" sink | tar -x -C "$out/target"
compare_tree "$out/target/sink"
printf '# Optional reference-only pin for harness/compatibility & harness/bench\nstag=%s\n# Vendored library pins\nsink=%s\nstdlib=%s\n' "$stag" "$revision" "$stdlib" > bootstrap/pins
