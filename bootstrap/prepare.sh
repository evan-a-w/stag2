#!/usr/bin/env bash
# Validate before starting a compiler process. Nix source archives have no Git metadata.
set -euo pipefail
unset CDPATH
cd "$(dirname "$0")/.."

if ! command -v node >/dev/null; then
  echo 'Install Node.js 24 and put node on PATH.' >&2
  exit 1
fi
if ! node --input-type=module -e 'import "./cli/host/node/platform.mjs"'; then
  echo 'Cannot load the bootstrap host module. Check the checkout and use Node.js 24.' >&2
  exit 1
fi

if [[ ! -f sink/sink/stag || ! -f stag-stdlib/stdlib/prelude/prelude.stag ]]; then
  echo 'Missing dependency sources. Run git submodule update --init --recursive' >&2
  exit 1
fi
if ! node --input-type=module -e 'import "./stag-stdlib/parallel/node/parallel_node.mjs"'; then
  echo 'Cannot load the bootstrap worker module. Check the stag-stdlib submodule and use Node.js 24.' >&2
  exit 1
fi
if [[ -e .git ]]; then
  # Compare with the index so staged dependency updates can be tested before commit.
  for dep in sink stag-stdlib; do
    entry=$(git ls-files --stage -- "$dep" ":(exclude)$dep/*")
    read -r mode expected stage path <<<"$entry"
    if [[ $mode != 160000 || $stage != 0 || $path != "$dep" || ! -e $dep/.git ]]; then
      echo "Missing Git checkout or unresolved gitlink for $dep. Run git submodule update --init --recursive" >&2
      exit 1
    fi
    actual=$(
      vars=$(git rev-parse --local-env-vars)
      for var in $vars; do unset "$var"; done
      git -C "$dep" rev-parse --verify HEAD
    )
    if [[ $actual != "$expected" ]]; then
      echo "$dep is at $actual, expected $expected. Run git submodule update --init --recursive" >&2
      exit 1
    fi
  done
  if [[ ${1:-} == --clean ]]; then
    git diff --exit-code --ignore-submodules=none -- sink stag-stdlib
  fi
fi
