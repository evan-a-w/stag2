#!/usr/bin/env bash
set -euo pipefail
ir=$1
out=$2
runtime=${STAG2_RUNTIME:---no-runtime}
"$STAG2_JIT" --offsets "$runtime" "$ir" "$ir" > "$out/cycle.out" 2> "$out/cycle.log" || {
  cat "$out/cycle.log" >&2
  exit 1
}
node --input-type=module - "$out" <<'JS'
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

const dir = process.argv[2];
const data = readFileSync(dir + '/cycle.out');
const log = readFileSync(dir + '/cycle.log', 'utf8').trimEnd().split('\n');
let at = 0;
for (const index of [0, 1]) {
  for (const expected of ['42', 'Cyclic global initialisation']) {
    const hit = /^checkpoint \d+ (\d+)$/.exec(log.shift());
    assert.ok(hit);
    const end = Number(hit[1]);
    assert.deepEqual(data.subarray(at, end), Buffer.from(expected));
    at = end;
  }
  const done = /^case (\d+) compile_us \d+ run_us \d+ status 0 stdout_end (\d+)$/.exec(log.shift());
  assert.ok(done);
  assert.equal(Number(done[1]), index);
  assert.equal(Number(done[2]), at);
}
assert.equal(at, data.length);
assert.deepEqual(log, []);
JS
