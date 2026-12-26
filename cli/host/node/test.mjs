import assert from 'node:assert/strict'
import { spawn, spawnSync } from 'node:child_process'
import { closeSync, constants as fsConstants, existsSync, mkdirSync, mkdtempSync, openSync, readFileSync, realpathSync, rmSync, statSync, symlinkSync, writeFileSync } from 'node:fs'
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
  const sibling = decode(ok(host.temp_dir_in(encode(dir), 'sib-')))
  assert.equal(dirname(sibling), dir)
  assert.equal(host.temp_dir_in(encode(dir), 'a/b').$tag, 'Error')
  // Verify every available backend (util-linux flock CLI and/or python3 fcntl.flock):
  // require at least one, probe via an independently opened fd with that backend
  // (without assuming python3 on flock-only hosts or flock on macOS), and verify
  // the lock stays held by Node's own open file description after spawnSync exits.
  const findExecutable = name => {
    for (const entry of (process.env.PATH || '').split(':')) {
      if (!entry) continue
      const candidate = join(entry, name)
      try {
        const st = statSync(candidate)
        if (st.isFile() && (st.mode & 0o111) !== 0) return candidate
      } catch {}
    }
    return null
  }
  const availableBackends = ['flock', 'python3'].filter(b => findExecutable(b) !== null)
  assert.ok(availableBackends.length > 0, 'Expected at least one kernel flock backend (flock or python3) on PATH')
  const probeLock = (lockPath, backend) => {
    const probeFd = openSync(lockPath, fsConstants.O_RDWR)
    try {
      return host.tryFlockFd(probeFd, backend, 5000).kind
    } finally {
      closeSync(probeFd)
    }
  }
  for (const backend of availableBackends) {
    const lockPath = join(dir, `test-${backend}.lock`)
    const lockFd = ok(host.acquireLockWithBackend(encode(lockPath), backend))
    const ino1 = statSync(lockPath).ino
    assert.equal(probeLock(lockPath, backend), 'busy',
      `Expected kernel flock to remain held by parent fd (${backend})`)
    ok(host.releaseLock(lockFd))
    assert.equal(statSync(lockPath).ino, ino1,
      `Lockfile inode must remain stable across release (${backend})`)
    assert.equal(probeLock(lockPath, backend), 'acquired',
      `Expected kernel flock to be released after closeSync (${backend})`)
  }
  // Exercise real ENOENT fallback with isolated PATH environments:
  // (a) python3-only PATH (flock missing -> transparent fallback to python3)
  const pyBin = findExecutable('python3')
  if (pyBin) {
    const pyOnlyDir = join(dir, 'path-py-only')
    mkdirSync(pyOnlyDir)
    symlinkSync(pyBin, join(pyOnlyDir, 'python3'))
    const fbLock = join(dir, 'fallback-py.lock')
    const fbRes = spawnSync(process.execPath, ['--input-type=module', '-e',
      `import * as h from ${JSON.stringify(new URL('./platform.mjs', import.meta.url).href)};
       const r = h.acquireLock(${JSON.stringify(encode(fbLock))});
       if (r.$tag !== 'Ok') { console.error(r._0); process.exit(2); }
       const rel = h.releaseLock(r._0);
       if (rel.$tag !== 'Ok') { console.error(rel._0); process.exit(3); }`
    ], { env: { ...process.env, PATH: pyOnlyDir }, encoding: 'utf8' })
    assert.equal(fbRes.status, 0, `Expected ENOENT fallback from flock to python3: ${fbRes.stderr}`)
  }
  // (b) empty PATH (neither flock nor python3 -> immediate clean error)
  const emptyPathDir = join(dir, 'path-empty')
  mkdirSync(emptyPathDir)
  const noBackendRes = spawnSync(process.execPath, ['--input-type=module', '-e',
    `import * as h from ${JSON.stringify(new URL('./platform.mjs', import.meta.url).href)};
     const r = h.acquireLock(${JSON.stringify(encode(join(dir, 'no-backend.lock')))});
     if (r.$tag !== 'Error' || !String(r._0).includes('neither flock nor python3')) {
       console.error('unexpected:', r); process.exit(2);
     }`
  ], { env: { ...process.env, PATH: emptyPathDir }, encoding: 'utf8' })
  assert.equal(noBackendRes.status, 0, `Expected clean error with empty PATH: ${noBackendRes.stderr}`)
  // Unknown backend string fails loudly rather than spinning
  assert.equal(host.acquireLockWithBackend(encode(join(dir, 'bad.lock')), 'no-such-backend').$tag, 'Error')
  // Default acquireLock + SIGKILL on a Node process immediately frees kernel flock
  const killLock = join(dir, 'kill.lock')
  const killReady = join(dir, 'kill.ready')
  const victim = spawn(process.execPath, ['--input-type=module', '-e',
    `import * as h from ${JSON.stringify(new URL('./platform.mjs', import.meta.url).href)};
     import { writeFileSync } from 'node:fs';
     const r = h.acquireLock(${JSON.stringify(encode(killLock))});
     if (r.$tag !== 'Ok') process.exit(2);
     writeFileSync(${JSON.stringify(killReady)}, '1');
     setInterval(() => {}, 1000);`
  ], { stdio: 'ignore' })
  const waitStart = Date.now()
  while (!existsSync(killReady)) {
    if (Date.now() - waitStart > 10000) throw Error('Timed out waiting for victim lock holder')
    Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 10)
  }
  victim.kill('SIGKILL')
  // Immediately acquire the same kernel flock after SIGKILL
  const afterKill = ok(host.acquireLock(encode(killLock)))
  ok(host.releaseLock(afterKill))
  // Multi-waiter mutual exclusion: 4 simultaneous Node workers append enter/exit
  // pairs under acquireLock/releaseLock and must never interleave!
  const multiLock = join(dir, 'multi.lock')
  const multiLog = join(dir, 'multi.log')
  const workerScript = `
    import * as h from ${JSON.stringify(new URL('./platform.mjs', import.meta.url).href)};
    import { appendFileSync } from 'node:fs';
    const id = process.argv[1];
    const r = h.acquireLock(${JSON.stringify(encode(multiLock))});
    if (r.$tag !== 'Ok') process.exit(2);
    appendFileSync(${JSON.stringify(multiLog)}, 'enter:' + id + '\\n');
    Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 25);
    appendFileSync(${JSON.stringify(multiLog)}, 'exit:' + id + '\\n');
    const rel = h.releaseLock(r._0);
    if (rel.$tag !== 'Ok') process.exit(3);
  `
  const workers = ['0', '1', '2', '3'].map(id =>
    spawn(process.execPath, ['--input-type=module', '-e', workerScript, id], { stdio: 'inherit' })
  )
  await Promise.all(workers.map(w => new Promise((res, rej) =>
    w.on('exit', code => code === 0 ? res() : rej(Error('worker exit ' + code)))
  )))
  const events = readFileSync(multiLog, 'utf8').trim().split('\n')
  assert.equal(events.length, 8, events)
  for (let i = 0; i < 8; i += 2) {
    assert.ok(events[i].startsWith('enter:'), events)
    assert.equal(events[i + 1], 'exit:' + events[i].slice('enter:'.length), events)
  }
  // Missing parent directory fails immediately without spinning
  assert.equal(host.acquireLock(encode(join(dir, 'no-such-dir', 'x.lock'))).$tag, 'Error')
  const movedSrc = encode(join(dir, 'src-dir'))
  const movedDst = encode(join(dir, 'dst-dir'))
  ok(host.ensureDirectory(movedSrc))
  ok(host.renamePath(movedSrc, movedDst))
  assert.equal(ok(host.stat_is_dir(movedDst))._0, true)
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
