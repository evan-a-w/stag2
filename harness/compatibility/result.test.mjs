import assert from 'node:assert/strict'
import test from 'node:test'
import { disposition } from './result.mjs'

const pass = { status: 0, signal: null, correction: null, stdout: '', stderr: '' }
const failure = { ...pass, status: 1 }
test('matching failures do not earn coverage', () => {
  assert.equal(disposition(failure, failure), 'baseline-failed')
  assert.equal(disposition(pass, failure), 'candidate-failed')
  assert.equal(disposition(pass, { ...failure, correction: '' }), 'expect-mismatch')
  assert.equal(disposition(pass, { ...failure, signal: 'SIGKILL' }), 'process-failed')
  assert.equal(disposition(pass, { ...pass, error: 'ETIMEDOUT' }), 'process-failed')
})
test('require matching output bytes on both channels', () => {
  assert.equal(disposition(pass, pass), 'file-passed')
  assert.equal(disposition(pass, { ...pass, stdout: 'AA==' }), 'output-mismatch')
  assert.equal(disposition(pass, { ...pass, stderr: '/w==' }), 'output-mismatch')
})
