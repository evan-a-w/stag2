import assert from 'node:assert/strict'
import { spawn, spawnSync } from 'node:child_process'
import { closeSync, constants as fsConstants, existsSync, mkdirSync, mkdtempSync, openSync, readFileSync, realpathSync, rmSync, statSync, symlinkSync, writeFileSync } from 'node:fs'
import { fileURLToPath } from 'node:url'
import { createServer } from 'node:net'
import { once } from 'node:events'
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

  // ---- Async OS process pool & persistent framed-IPC worker tests ----
  const mkArray = items => ({ $buf: items, $len: items.length })
  const mkList = items => items.reduceRight((tail, head) => ({
    $tag: 'Cons', _0: { $box: [head, tail] }
  }), { $tag: 'Nil' })

  assert.ok(host.cpu_count() >= 1n)
  assert.equal(host.pid(), BigInt(process.pid))

  // Empty wait_any returns None
  assert.deepEqual(ok(host.wait_any(mkList([]), 0n)), { $tag: 'None' })

  // Missing command fails immediately on spawn_async
  assert.equal(
    host.spawn_async(mkArray([encode('no-such-binary-xyz-stag')]),
      { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }).$tag,
    'Error'
  )

  // Parallel spawn_async + wait_any + kill_process
  const sleepCmd = mkArray([process.execPath, '-e', 'setTimeout(() => process.exit(0), 120)'].map(encode))
  const blockCmd = mkArray([process.execPath, '-e', 'setInterval(() => {}, 1000)'].map(encode))
  const p1 = ok(host.spawn_async(sleepCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  const p2 = ok(host.spawn_async(sleepCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  const p3 = ok(host.spawn_async(blockCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  assert.notEqual(host.process_id(p1), host.process_id(p2))

  // Non-blocking poll and bounded timeout on blocker return None
  assert.deepEqual(ok(host.wait_any(mkList([p3]), 0n)), { $tag: 'None' })
  assert.deepEqual(ok(host.wait_any(mkList([p3]), 25n)), { $tag: 'None' })

  // Reap p1 and p2 via wait_any
  const remainingProcs = new Set([p1, p2])
  while (remainingProcs.size > 0) {
    const res = ok(host.wait_any(mkList([...remainingProcs]), 5000n))
    assert.equal(res.$tag, 'Some')
    const [doneId, outcome] = res._0
    assert.deepEqual(outcome, { $tag: 'Exited', _0: 0n })
    assert.ok(remainingProcs.delete(doneId))
  }

  // A TERM-ignoring grandchild keeps a socket open. Closing it shows we
  // cancelled the whole group without relying on zombie reaping latency.
  if (process.platform !== 'win32') {
    const socket = join(dir, 'tree.sock')
    const server = createServer()
    server.listen(socket)
    await once(server, 'listening')
    try {
      const guest = `
        process.on('SIGTERM', () => {})
        require('node:net').connect(${JSON.stringify(socket)})
        setTimeout(() => process.exit(1), 5000)
      `
      const leader = `
        require('node:child_process').spawn(process.execPath, ['-e', ${JSON.stringify(guest)}])
      `
      const tree = ok(host.spawn_async(mkArray([process.execPath, '-e', leader].map(encode)),
        { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
      const [peer] = await once(server, 'connection', {signal: AbortSignal.timeout(5000)})
      const closed = once(peer, 'close', {signal: AbortSignal.timeout(2000)})
      ok(host.kill_process(tree))
      const result = ok(host.wait_any(mkList([tree]), 2000n))
      assert.equal(result.$tag, 'Some')
      assert.equal(result._0[1].$tag, 'Signaled')
      await closed

      // An inner suite timeout must reap the worker's child as well.
      const app = fileURLToPath(new URL('../../../build_system/build_app/', import.meta.url))
      const bundle = join(dir, 'hang.mjs')
      const spec = join(dir, 'spec.json')
      const errors = join(dir, 'coord.err')
      writeFileSync(bundle, `
        import { spawn } from 'node:child_process'
        export default function run() {
          spawn(process.execPath, ['-e', ${JSON.stringify(guest)}])
          Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 5000)
        }
      `)
      writeFileSync(spec, JSON.stringify({
        execPath: process.execPath, stackFlags: [], worker: join(app, 'js_test_worker.mjs'),
        bundle, tasks: [{idx: 0, out: join(dir, 'result.json')}],
        workerCount: 1, isolate: false, suiteTimeoutMs: 1500
      }))
      const cmd = mkArray([process.execPath, join(app, 'js_test_coord.mjs'), spec].map(encode))
      const coord = ok(host.spawn_async(cmd, { $tag: 'Null' }, { $tag: 'Null' },
        { $tag: 'File', _0: encode(errors) }))
      const [descendant] = await once(server, 'connection', {signal: AbortSignal.timeout(4000)})
      const gone = once(descendant, 'close', {signal: AbortSignal.timeout(3500)})
      assert.equal(ok(host.wait_any(mkList([coord]), 3000n)).$tag, 'Some')
      assert.match(readFileSync(errors, 'utf8'), /timed out \(suite 0\)/)
      await gone
    } finally {
      server.close()
    }
  }

  // Kill p3 and verify Signaled 9 (SIGKILL)
  ok(host.kill_process(p3))
  const killed = ok(host.wait_any(mkList([p3]), 5000n))
  assert.equal(killed.$tag, 'Some')
  assert.equal(killed._0[0], p3)
  assert.equal(killed._0[1].$tag, 'Signaled')

  // Regression [HIGH #1]: Monotonic parent-side IDs across coordinator restart.
  // Coordinator just shut down (0 active handles). Spawn A, reap A (stops coordinator),
  // spawn B -> stale handle A must NOT match or kill B.
  const quickCmd = mkArray([process.execPath, '-e', 'process.exit(0)'].map(encode))
  const procA = ok(host.spawn_async(quickCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  const reapA = ok(host.wait_any(mkList([procA]), 5000n))
  assert.equal(reapA.$tag, 'Some')
  assert.equal(reapA._0[0], procA)
  const procB = ok(host.spawn_async(blockCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  assert.notEqual(host.process_id(procA), host.process_id(procB))
  assert.equal(host.kill_process(procA).$tag, 'Error')
  assert.equal(host.wait_any(mkList([procA]), 0n).$tag, 'Error')
  // B must still be running (non-blocking poll returns None)
  assert.deepEqual(ok(host.wait_any(mkList([procB]), 0n)), { $tag: 'None' })
  ok(host.kill_process(procB))
  const reapB = ok(host.wait_any(mkList([procB]), 5000n))
  assert.equal(reapB.$tag, 'Some')
  assert.equal(reapB._0[0], procB)

  // Regression [HIGH #2]: Invalid spawn args (empty, NUL byte, bad redirect path) fail immediately without hanging.
  assert.equal(host.spawn_async(mkArray([]), { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }).$tag, 'Error')
  assert.equal(
    host.spawn_async(mkArray([encode(process.execPath), encode('bad\0arg')]),
      { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }).$tag,
    'Error'
  )
  assert.equal(
    host.spawn_async(quickCmd, { $tag: 'File', _0: encode(join(dir, 'no-such-input-file')) },
      { $tag: 'Null' }, { $tag: 'Null' }).$tag,
    'Error'
  )

  // Regression [MEDIUM #4]: Huge timeout (> 2^31 - 1 ms) must NOT wrap to 1ms.
  const pHuge = ok(host.spawn_async(sleepCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  const hugeRes = ok(host.wait_any(mkList([pHuge]), 1n << 40n))
  assert.equal(hugeRes.$tag, 'Some')
  assert.equal(hugeRes._0[0], pHuge)
  assert.deepEqual(hugeRes._0[1], { $tag: 'Exited', _0: 0n })

  // Regression [HIGH #2]: Repeated short 0ms & 1ms timeouts on a live silent child must never hang.
  const pSilent = ok(host.spawn_async(blockCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
  for (let i = 0; i < 20; i++) {
    assert.deepEqual(ok(host.wait_any(mkList([pSilent]), 0n)), { $tag: 'None' })
    assert.deepEqual(ok(host.wait_any(mkList([pSilent]), 1n)), { $tag: 'None' })
  }
  ok(host.kill_process(pSilent))
  const silentReap = ok(host.wait_any(mkList([pSilent]), 5000n))
  assert.equal(silentReap.$tag, 'Some')

  // Regression [HIGH #1]: Pre-handler coordinator boot failure must fail cleanly (not hang forever).
  const failPreload = join(dir, 'fail_in_worker.cjs')
  writeFileSync(failPreload,
    'const { isMainThread } = require("node:worker_threads");\n' +
    'if (!isMainThread) throw new Error("simulated pre-handler worker boot crash");\n'
  )
  const bootCrashRes = spawnSync(process.execPath, [
    '-r', failPreload, '--input-type=module', '-e',
    `import * as h from ${JSON.stringify(new URL('./platform.mjs', import.meta.url).href)};
     const r = h.spawn_async({ $buf: [${JSON.stringify(encode(process.execPath))}, '-e', '0'], $len: 3 },
       { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' });
     if (r.$tag !== 'Error') { console.error('expected Error, got', r); process.exit(2); }`
  ], { timeout: 10000, encoding: 'utf8' })
  assert.equal(bootCrashRes.status, 0,
    `Expected clean coordinator startup error without hanging: status=${bootCrashRes.status} signal=${bootCrashRes.signal} stderr=${bootCrashRes.stderr}`)

  // Regression [MEDIUM]: Non-blocking async stdio open (FIFO) in a subprocess with
  // STAG_HOST_NODE_HEARTBEAT_MS=50 and STAG_HOST_NODE_STALL_MS=250 while FIFO writer delays 700ms
  // (>2.5x stall threshold). Would strictly fail if synchronous openSync blocked the coordinator loop!
  const fifoPath = join(dir, 'slow.fifo')
  const fifoOutPath = join(dir, 'fifo.out')
  const mkfifoRes = spawnSync('mkfifo', [fifoPath])
  if (mkfifoRes.status === 0) {
    const fifoSub = spawnSync(process.execPath, ['--input-type=module', '-e', `
      import assert from 'node:assert/strict';
      import { spawn } from 'node:child_process';
      import { readFileSync } from 'node:fs';
      import * as h from ${JSON.stringify(new URL('./platform.mjs', import.meta.url).href)};
      const enc = s => Buffer.from(s).toString('latin1');
      const arr = xs => ({ $buf: xs, $len: xs.length });
      const lst = xs => xs.reduceRight((t, hd) => ({ $tag: 'Cons', _0: { $box: [hd, t] } }), { $tag: 'Nil' });
      const ok_ = r => { assert.equal(r.$tag, 'Ok', r._0); return r._0; };
      const blk = arr([process.execPath, '-e', 'setInterval(() => {}, 1000)'].map(enc));
      const childA = ok_(h.spawn_async(blk, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }));
      const writer = spawn(process.execPath, ['-e',
        'const fs = require("node:fs"); setTimeout(() => fs.writeFileSync(' + ${JSON.stringify(JSON.stringify(fifoPath))} + ', "fifo-payload"), 700);'
      ], { stdio: 'ignore' });
      const cat = arr([process.execPath, '-e', 'const fs = require("node:fs"); process.stdout.write(fs.readFileSync(0, "utf8"));'].map(enc));
      const childB = ok_(h.spawn_async(
        cat,
        { $tag: 'File', _0: enc(${JSON.stringify(fifoPath)}) },
        { $tag: 'File', _0: enc(${JSON.stringify(fifoOutPath)}) },
        { $tag: 'Null' }
      ));
      const reapB = ok_(h.wait_any(lst([childB]), 5000n));
      assert.equal(reapB.$tag, 'Some');
      assert.equal(reapB._0[0], childB);
      assert.deepEqual(reapB._0[1], { $tag: 'Exited', _0: 0n });
      assert.equal(readFileSync(${JSON.stringify(fifoOutPath)}, 'utf8'), 'fifo-payload');
      await new Promise((res, rej) => writer.on('exit', c => c === 0 ? res() : rej(Error('writer ' + c))));
      assert.deepEqual(ok_(h.wait_any(lst([childA]), 0n)), { $tag: 'None' });
      ok_(h.kill_process(childA));
      const reapA = ok_(h.wait_any(lst([childA]), 5000n));
      assert.equal(reapA.$tag, 'Some');
      assert.equal(reapA._0[0], childA);
    `], {
      env: { ...process.env, STAG_HOST_NODE_HEARTBEAT_MS: '50', STAG_HOST_NODE_STALL_MS: '250' },
      timeout: 10000,
      encoding: 'utf8',
    })
    assert.equal(fifoSub.status, 0, `FIFO async-open regression failed: ${fifoSub.stderr}`)
  }

  // Regression [HIGH #1]: Coordinator reset after child exit (before wait_any consumes it)
  // must NEVER invoke parent process.kill(reapedPid, ...).
  {
    const pidFile = join(dir, 'exited.pid')
    const shortCmd = mkArray([process.execPath, '-e',
      `require('node:fs').writeFileSync(${JSON.stringify(pidFile)}, String(process.pid)); process.exit(0);`
    ].map(encode))
    ok(host.spawn_async(shortCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
    const waitCell = new Int32Array(new SharedArrayBuffer(4))
    let childPid = 0
    for (let i = 0; i < 200; i++) {
      if (existsSync(pidFile)) {
        const txt = readFileSync(pidFile, 'utf8').trim()
        if (txt) { childPid = Number(txt); break }
      }
      Atomics.wait(waitCell, 0, 0, 10)
    }
    assert.ok(childPid > 0, 'expected short child to write its PID')
    // Wait until the OS/libuv has genuinely reaped childPid (process.kill(pid, 0) -> ESRCH)
    let reaped = false
    for (let i = 0; i < 200; i++) {
      try { process.kill(childPid, 0) } catch (e) { if (e.code === 'ESRCH') { reaped = true; break } }
      Atomics.wait(waitCell, 0, 0, 10)
    }
    assert.ok(reaped, 'expected short child to be reaped before abort')
    const killCalls = []
    const origKill = process.kill
    process.kill = (...args) => { killCalls.push(args); return origKill.apply(process, args) }
    try {
      host._testAbortCoordinator()
    } finally {
      process.kill = origKill
    }
    assert.equal(killCalls.length, 0, `Expected 0 parent process.kill calls, got ${JSON.stringify(killCalls)}`)
  }

  // Regression [HIGH #2]: Coordinator failure after spawn before reply ack must kill the
  // newly spawned child via its ChildProcess handle (no orphan, 0 parent process.kill calls).
  // Coordinator writes child.pid synchronously right after spawn before throwing, so the
  // PID file and bounded ESRCH assertions run unconditionally.
  {
    const pidFile = join(dir, 'orphan.pid')
    const holdCmd = mkArray([process.execPath, '-e', 'setInterval(() => {}, 1000)'].map(encode))
    const killCalls = []
    const origKill = process.kill
    process.kill = (...args) => { killCalls.push(args); return origKill.apply(process, args) }
    let res
    try {
      res = host._testSpawnFailAfterSpawn(holdCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }, pidFile)
    } finally {
      process.kill = origKill
    }
    assert.equal(res.$tag, 'Error')
    assert.equal(killCalls.length, 0, `Expected 0 parent process.kill calls, got ${JSON.stringify(killCalls)}`)
    assert.ok(existsSync(pidFile), 'expected coordinator to write spawned child PID before throwing')
    const orphanPid = Number(readFileSync(pidFile, 'utf8').trim())
    assert.ok(Number.isInteger(orphanPid) && orphanPid > 0, `expected valid positive PID, got ${orphanPid}`)
    const waitCell = new Int32Array(new SharedArrayBuffer(4))
    let dead = false
    for (let i = 0; i < 200; i++) {
      try { process.kill(orphanPid, 0) } catch (e) { if (e.code === 'ESRCH') { dead = true; break } }
      Atomics.wait(waitCell, 0, 0, 10)
    }
    assert.ok(dead, `Child ${orphanPid} was orphaned after post-spawn coordinator crash`)
  }

  // Regression [HIGH #3]: Post-spawn signal error (EPERM from child.kill) must return a single
  // error (not success) AND retain ownership of the live child so subsequent kill/wait_any work.
  {
    const pLive = ok(host.spawn_async(blockCmd, { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' }))
    ok(host._testFailNextKillEperm(pLive))
    const killErr = host.kill_process(pLive)
    assert.equal(killErr.$tag, 'Error')
    assert.equal(killErr._0, 'EPERM')
    // Live child must still be owned and running
    assert.deepEqual(ok(host.wait_any(mkList([pLive]), 0n)), { $tag: 'None' })
    // Subsequent real kill + wait_any must succeed and reap it cleanly
    ok(host.kill_process(pLive))
    const reapedLive = ok(host.wait_any(mkList([pLive]), 5000n))
    assert.equal(reapedLive.$tag, 'Some')
    assert.equal(reapedLive._0[0], pLive)
    assert.equal(reapedLive._0[1].$tag, 'Signaled')
  }

  // spawn_async_env: overrides and adds child env vars without mutating parent.
  {
    const envOut = join(dir, 'env.out')
    const envCmd = mkArray([process.execPath, '-e',
      'process.stdout.write((process.env.STAG_NODE_ENV_A || "") + "|" + (process.env.STAG_NODE_ENV_B || ""))'
    ].map(encode))
    const prevA = process.env.STAG_NODE_ENV_A
    process.env.STAG_NODE_ENV_A = 'parent'
    delete process.env.STAG_NODE_ENV_B
    try {
      const overrides = mkList([
        [encode('STAG_NODE_ENV_A'), encode('overrideA')],
        [encode('STAG_NODE_ENV_B'), encode('addedB')],
      ])
      const pid = ok(host.spawn_async_env(envCmd, overrides, { $tag: 'Null' }, { $tag: 'File', _0: encode(envOut) }, { $tag: 'Null' }))
      const res = ok(host.wait_any(mkList([pid]), 5000n))
      assert.equal(res.$tag, 'Some')
      assert.deepEqual(res._0[1], { $tag: 'Exited', _0: 0n })
      assert.equal(readFileSync(envOut, 'utf8'), 'overrideA|addedB')
      assert.equal(process.env.STAG_NODE_ENV_A, 'parent')
      assert.equal(process.env.STAG_NODE_ENV_B, undefined)
      const bad = host.spawn_async_env(envCmd, mkList([[encode('A=B'), encode('v')]]), { $tag: 'Null' }, { $tag: 'Null' }, { $tag: 'Null' })
      assert.equal(bad.$tag, 'Error')
    } finally {
      if (prevA === undefined) delete process.env.STAG_NODE_ENV_A
      else process.env.STAG_NODE_ENV_A = prevA
    }
  }
} finally {
  if (previous === undefined) delete process.env.TMPDIR
  else process.env.TMPDIR = previous
  rmSync(dir, {recursive:true, force:true})
}
