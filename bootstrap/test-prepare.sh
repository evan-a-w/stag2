#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
tmp=$(cd "$tmp" && pwd -P)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp"/{bootstrap,cli/host/node,stag-stdlib/parallel/node}
cp stag-stdlib/parallel/node/parallel_node.mjs "$tmp/stag-stdlib/parallel/node/"
cp bootstrap/prepare.sh "$tmp/bootstrap/"
cp cli/host/node/platform.mjs "$tmp/cli/host/node/"
cd "$tmp"

# Keep the caller's repository, index, hooks and signing settings out of the fixtures.
env -i PATH="$PATH" HOME="$tmp" GIT_CONFIG_NOSYSTEM=1 bash -eu -o pipefail <<'FIXTURE'
reject() {
  if "$@" >/dev/null 2>&1; then
    echo "Unexpected success for $*" >&2
    exit 1
  fi
}

reject bash bootstrap/prepare.sh
mkdir -p sink/sink stag-stdlib/stdlib/prelude
touch sink/sink/stag stag-stdlib/stdlib/prelude/prelude.stag
bash bootstrap/prepare.sh --clean
mkdir bin
printf '#!/bin/sh\nexit 1\n' > bin/node
chmod +x bin/node
reject env PATH="$PWD/bin:$PATH" bash bootstrap/prepare.sh

# Exercise actual gitlinks entirely offline, with no changes to the user's index.
git init -q
reject bash bootstrap/prepare.sh
commit_fixture() {
  git -C "$1" -c user.name=Test -c user.email=test@example.invalid commit -qm fixture
}
for dep in sink stag-stdlib; do
  git init -q "$dep"
  git -C "$dep" add .
  commit_fixture "$dep"
  git update-index --add --cacheinfo 160000,"$(git -C "$dep" rev-parse HEAD)","$dep"
done
bash bootstrap/prepare.sh --clean
touch sink/new.stag
bash bootstrap/prepare.sh
reject bash bootstrap/prepare.sh --clean
git -C sink add new.stag
commit_fixture sink
reject bash bootstrap/prepare.sh
git add sink
bash bootstrap/prepare.sh --clean
mv sink/.git hidden
reject bash bootstrap/prepare.sh
FIXTURE
echo 'Bootstrap prerequisite checks passed'
