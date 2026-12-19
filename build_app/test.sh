#!/usr/bin/env bash
set -euo pipefail
compiler=$1
mkdir "$2"
cd "$2"

run_build() {
  node "$compiler" "$@"
}

reject() {
  local message=$1
  shift
  local status=0
  run_build "$@" >out 2>err || status=$?
  test "$status" = 1
  grep -Fq "$message" err
}

reject 'No stag-project' build
touch stag-project
mkdir bin test .ignored _ignored
printf 'invalid\n' > .ignored/stag
printf 'invalid\n' > _ignored/stag
ln -s . loop

# The library lives under a non-UTF-8 directory name on byte-oriented hosts.
node --input-type=module <<'JS'
import {mkdirSync, writeFileSync} from 'node:fs'
const directory = process.platform === 'darwin' ? Buffer.from('máth') : Buffer.from([109, 255])
mkdirSync(directory)
const write = (file, contents) =>
  writeFileSync(Buffer.concat([directory, Buffer.from('/' + file)]), contents)
write('stag', '(library (name math))\n')
write('ops.stag', 'let add x y = Int.add x y\nlet hidden = 0\n')
write('ops.stagi', 'val add : int -> int -> int\n')
JS
printf '(executable (name demo) (libraries math))\n' > bin/stag
printf 'let _ = print_endline (Int.to_string (Math.Ops.add 40 2))\n' > bin/main.stag
printf '(test (name checks) (libraries math))\n' > test/stag
printf 'let n = Math.Ops.add 1 2\n' > test/check.stag

cd bin
run_build build
printf '42\n' > expected
run_build exec demo > actual
cmp expected actual
run_build compile --target=js -o 'compiled output.mjs' demo
node 'compiled output.mjs' > actual
cmp expected actual
run_build compile demo --target=js
node demo.mjs > actual
cmp expected actual
reject 'Expected an executable' exec math
reject 'Unknown executable' exec missing
printf 'let n = Math.Ops.hidden\n' > ../test/check.stag
reject 'unbound-value' build
run_build exec demo > actual
cmp expected actual
printf '(executable (name demo) (libraries math) (js_externals host.mjs))\n' > stag
reject 'js-externals' compile --target=js demo
printf '(executable (name demo) (libraries absent))\n' > stag
reject 'unknown-library' exec demo
echo 'Project discovery, checking, execution and JS compilation passed'
