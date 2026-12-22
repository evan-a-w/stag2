import assert from 'node:assert/strict'
import { runJsBundle } from './host.mjs'

const run = (timeout, source) => runJsBundle(source, 1, 1, false, timeout)
assert.equal(run(60000n, 'export default () => []').$tag, 'Ok')

// A finite slow task succeeds if the coordinator ignores the shorter limit.
const slow = run(500n, `export default () => {
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 3000)
  return []
}`)
assert.equal(slow.$tag, 'Error')
assert.match(slow._0, /timed out/)
