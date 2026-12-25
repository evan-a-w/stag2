import assert from 'node:assert/strict'
import { mkdtempSync, readFileSync, realpathSync, rmSync, statSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join } from 'node:path'
import * as host from './platform.mjs'

const encode = s => Buffer.from(s).toString('latin1')
const decode = s => Buffer.from(s, 'latin1').toString()
const ok = result => {
  assert.equal(result.$tag, 'Ok', result._0)
  return result._0
}

const dir = mkdtempSync(join(realpathSync.native(tmpdir()), 'stag-host-'))
const previous = process.env.TMPDIR
try {
  process.env.TMPDIR = dir
  for (const prefix of ['', '.', '..', 'test-']) {
    const path = decode(ok(host.temp_dir(prefix)))
    assert.equal(dirname(path), dir)
  }
  for (const prefix of ['a\0b', 'a/b']) assert.equal(host.temp_dir(prefix).$tag, 'Error')
  for (const name of ['constructor', 'toString', 'a\0b']) {
    if (!Object.hasOwn(process.env, name)) assert.equal(host.envVar(name).$tag, 'None')
  }
  assert.equal(host.resolve_bare_js_import_url('', '.', 'a\0b').$tag, 'Error')
  const path = join(dir, 'output')
  const output = { $tag: 'File', _0: encode(path) }
  const args = [process.execPath, '-e', "process.stdout.write('a'); process.stderr.write('b')"]
  const result = ok(host.spawn({$buf: args.map(encode), $len: args.length},
    5000n, {$tag:'Null'}, output, output))
  assert.deepEqual(result, {$tag:'Exited', _0:0n})
  assert.equal(readFileSync(path, 'utf8'), 'ab')
  assert.equal(ok(host.writeStderr('')), undefined)
  for (const argv of [[], ['']]) {
    const invalid = host.spawn({$buf:argv, $len:argv.length}, 0n, {$tag:'Null'}, output, output)
    assert.equal(invalid.$tag, 'Error')
    assert.equal(readFileSync(path, 'utf8'), 'ab')
  }
  const mask = process.umask(0o077)
  try {
    ok(host.publishExecutable(encode(path), 'code'))
    assert.equal(statSync(path).mode & 0o777, 0o700)
  } finally {
    process.umask(mask)
  }
} finally {
  if (previous === undefined) delete process.env.TMPDIR
  else process.env.TMPDIR = previous
  rmSync(dir, {recursive:true, force:true})
}
