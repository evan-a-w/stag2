import { spawnSync } from 'node:child_process'
import { availableParallelism, cpus, tmpdir, constants } from 'node:os'
import { readSync, writeSync, chmodSync, closeSync, constants as fsConstants, openSync, lstatSync, mkdirSync, mkdtempSync, readdirSync,
  readlinkSync, realpathSync, renameSync, rmSync, statSync, unlinkSync, writeFileSync } from 'node:fs'
import { resolve, join } from 'node:path'
import { createRequire, isBuiltin } from 'node:module'
import { fileURLToPath, pathToFileURL } from 'node:url'
import { createHash, randomBytes } from 'node:crypto'
import { MessageChannel, Worker, receiveMessageOnPort } from 'node:worker_threads'

const bytes = path => Buffer.from(path, 'latin1')
const text = path => path.toString('latin1')

function attempt(action) {
  try {
    return { $tag: 'Ok', _0: action() }
  } catch (error) {
    return { $tag: 'Error', _0: Buffer.from(error.code ?? error.message, 'utf8').toString('latin1') }
  }
}

export function directoryNames(path) {
  return attempt(() => {
    const entries = readdirSync(bytes(path), { encoding: 'buffer' })
    return list(entries.map(text))
  })
}

export function canonicalDirectory() {
  return attempt(() => text(realpathSync.native('.', { encoding: 'buffer' })))
}

export function digest(contents) {
  return createHash('sha256').update(bytes(contents)).digest('hex')
}

export function envVar(name) {
  if (!name || name.includes('\0') || name.includes('=')) return { $tag: 'None' }
  const key = bytes(name).toString()
  if (!Object.hasOwn(process.env, key)) return { $tag: 'None' }
  const v = process.env[key]
  if (v === undefined) return { $tag: 'None' }
  return { $tag: 'Some', _0: Buffer.from(v, 'utf8').toString('latin1') }
}

export function ensureDirectory(path) {
  return attempt(() => {
    const name = bytes(path)
    try {
      mkdirSync(name)
    } catch (error) {
      if (error.code !== 'EEXIST' || !lstatSync(name).isDirectory()) throw error
    }
  })
}

const PYTHON_FLOCK_FD3 =
  'import errno,fcntl,os,sys\n' +
  'while True:\n' +
  ' try: fcntl.flock(3, fcntl.LOCK_EX | fcntl.LOCK_NB); sys.exit(0)\n' +
  ' except InterruptedError: continue\n' +
  ' except OSError as e:\n' +
  '  if e.errno in (errno.EWOULDBLOCK, errno.EAGAIN): sys.exit(11)\n' +
  '  sys.stderr.write(os.strerror(e.errno) if e.errno else str(e))\n' +
  '  sys.exit(12)\n'

let cachedFlockBackend = null

export function tryFlockFd(fd, backend, timeoutMs) {
  const opts = { stdio: ['ignore', 'ignore', 'pipe', fd] }
  if (timeoutMs !== undefined) {
    opts.timeout = Math.max(1, timeoutMs)
    opts.killSignal = 'SIGKILL'
  }
  let res
  if (backend === 'flock') {
    res = spawnSync('flock', ['-x', '-n', '-E', '11', '3'], opts)
  } else if (backend === 'python3') {
    res = spawnSync('python3', ['-c', PYTHON_FLOCK_FD3], opts)
  } else {
    throw Error(`Unknown lock backend: ${backend}`)
  }
  if (res.error) {
    if (res.error.code === 'ENOENT') return { kind: 'missing' }
    throw res.error
  }
  if (res.status === null) {
    throw Error(`${backend} terminated abnormally${res.signal ? ` (signal ${res.signal})` : ''}`)
  }
  if (res.status === 0) return { kind: 'acquired' }
  if (res.status === 11) return { kind: 'busy' }
  const detail = res.stderr ? res.stderr.toString('utf8').trim() : ''
  throw Error(detail || `${backend} failed with exit code ${res.status}`)
}

export function acquireLockWithBackend(path, forcedBackend) {
  return attempt(() => {
    if (!path || path.includes('\0')) throw Error('Invalid lock path')
    const fd = openSync(bytes(path), fsConstants.O_CREAT | fsConstants.O_RDWR, 0o644)
    const deadline = process.hrtime.bigint() + 120_000_000_000n
    let delay = 10
    try {
      for (;;) {
        const remainingNs = deadline - process.hrtime.bigint()
        if (remainingNs <= 0n) {
          throw Error('Timed out waiting for lock: ' + decode(path))
        }
        const remainingMs = Math.max(1, Number((remainingNs + 999_999n) / 1_000_000n))
        let outcome
        if (forcedBackend) {
          outcome = tryFlockFd(fd, forcedBackend, remainingMs)
          if (outcome.kind === 'missing') {
            throw Error(`Lock backend '${forcedBackend}' not found on PATH`)
          }
        } else if (cachedFlockBackend) {
          outcome = tryFlockFd(fd, cachedFlockBackend, remainingMs)
          if (outcome.kind === 'missing') {
            cachedFlockBackend = null
            continue
          }
        } else {
          outcome = tryFlockFd(fd, 'flock', remainingMs)
          if (outcome.kind === 'missing') {
            outcome = tryFlockFd(fd, 'python3', remainingMs)
            if (outcome.kind === 'missing') {
              throw Error('Cannot acquire kernel flock: neither flock nor python3 is available on PATH')
            }
            cachedFlockBackend = 'python3'
          } else {
            cachedFlockBackend = 'flock'
          }
        }
        if (outcome.kind === 'acquired') return fd
        if (process.hrtime.bigint() >= deadline) {
          throw Error('Timed out waiting for lock: ' + decode(path))
        }
        Atomics.wait(retrySignal, 0, 0, delay)
        delay = Math.min(delay * 2, 100)
      }
    } catch (error) {
      try { closeSync(fd) } catch {}
      throw error
    }
  })
}

export function acquireLock(path) {
  return acquireLockWithBackend(path, null)
}

export function releaseLock(fd) {
  return attempt(() => {
    closeSync(fd)
  })
}

export function renamePath(src, dst) {
  return attempt(() => {
    renameSync(bytes(src), bytes(dst))
  })
}

export function removeFile(path) {
  return attempt(() => {
    try { unlinkSync(bytes(path)) } catch (e) { if (e.code !== 'ENOENT') throw e }
  })
}

export const atomicWrite = (path, contents) => publish(path, contents, false)
export const publishExecutable = (path, contents) => publish(path, contents, true)
// Node may configure inherited pipes and sockets as non-blocking when
// constructing its stdio streams. The synchronous host API owns both
// descriptors while reading requests and writing replies.
// fs has no synchronous poll API. Back off if an inherited descriptor
// remains nonblocking (for example when the stream has no libuv handle).
const retrySignal = new Int32Array(new SharedArrayBuffer(4))
function transfer(operation) {
  for (;;) {
    try { return operation() }
    catch (error) {
      if (error.code === 'EINTR') continue
      if (error.code !== 'EAGAIN' && error.code !== 'EWOULDBLOCK') throw error
      Atomics.wait(retrySignal, 0, 0, 5)
    }
  }
}
export const readStdin = () => attempt(() => {
  process.stdin._handle?.setBlocking(true)
  const data = Buffer.allocUnsafe(16384)
  return text(data.subarray(0, transfer(() => readSync(0, data, 0, data.length))))
})

export const writeStdout = value => attempt(() => {
  process.stdout._handle?.setBlocking(true)
  const data = bytes(value)
  for (let i = 0; i < data.length;) {
    const n = transfer(() => writeSync(1, data, i, data.length - i))
    if (!n) throw Error('stdout write made no progress')
    i += n
  }
})

export const writeStderr = data => attempt(() => { process.stderr.write(bytes(data)) })

function publish(path, contents, executable) {
  return attempt(() => {
    const target = bytes(path)
    const info = lstatSync(target, { throwIfNoEntry: false })
    if (info && !info.isFile()) throw Error('Expected a regular file')
    const prefix = path.slice(0, path.lastIndexOf('/') + 1) + '.stag-'
    const dir = mkdtempSync(bytes(prefix), { encoding: 'buffer' })
    try {
      const temp = Buffer.concat([dir, Buffer.from('/new')])
      writeFileSync(temp, bytes(contents), { flag: 'wx', mode: executable ? 0o777 : 0o666 })
      if (info && !executable) chmodSync(temp, info.mode & 0o777)
      renameSync(temp, target)
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
}

export function pathKind(path) {
  return attempt(() => {
    const name = bytes(path)
    const info = lstatSync(name, { throwIfNoEntry: false })
    if (info?.isDirectory()) return { $tag: 'Directory' }
    if (info?.isFile() || (info?.isSymbolicLink() && statSync(name).isFile())) {
      return { $tag: 'File' }
    }
    return { $tag: 'Other' }
  })
}

export function monotonicNs() {
  return process.hrtime.bigint()
}

function list(items) {
  return items.reduceRight((tail, head) => ({
    $tag: 'Cons', _0: { $box: [head, tail] }
  }), { $tag: 'Nil' })
}

function collectStackFlags() {
  const stackFlags = []
  for (let i = 0; i < process.execArgv.length; i++) {
    const arg = process.execArgv[i]
    if (arg.startsWith('--stack-size=')) {
      stackFlags.push(arg)
    } else if (arg === '--stack-size' && i + 1 < process.execArgv.length) {
      stackFlags.push(arg, process.execArgv[++i])
    }
  }
  return stackFlags
}

const encode = value => Buffer.from(value).toString('latin1')
const decode = value => bytes(value).toString()
const some = value => ({ $tag: 'Some', _0: value })
function optional(action, missing) {
  return attempt(() => {
    try { return some(action()) } catch (e) {
      if (!missing.includes(e.code)) throw e
      return { $tag: 'None' }
    }
  })
}

export function environment() {
  return list(Object.entries(process.env).map(([k,v]) => [encode(k), encode(v)]))
}

// Kept for compatibility with bootstrap/seed/stag2_build.mjs.
export const is_darwin = () => process.platform === 'darwin'
export const os = () =>
  process.platform === 'darwin' ? { $tag: 'Darwin' }
  : process.platform === 'win32' ? { $tag: 'Windows' }
  : { $tag: 'Linux' }
// The bootstrap driver loads both host bindings. Use this same list for
// preflight checks, relocatable seed verification and compiler cache keys.
export const bootstrapModules = Object.freeze([
  import.meta.url,
  new URL('../../../stag-stdlib/parallel/node/parallel_node.mjs', import.meta.url).href
])
export const host_js_files = () => list(bootstrapModules.map(url => encode(fileURLToPath(url))))
export const default_node = () => encode(process.execPath)
export const node_flags = () => list(collectStackFlags())
export const executable_path = () => attempt(() => encode(realpathSync.native(process.argv[1])))
export const file_size = path => attempt(() => statSync(bytes(path), {bigint: true}).size)
export const fileRevision = path => optional(() => {
  const s = statSync(bytes(path), { bigint: true })
  return encode([s.dev, s.ino, s.size, s.mtimeNs, s.ctimeNs].join(':'))
}, ['ENOENT', 'ENOTDIR'])
export const stat_is_dir = path => optional(() => statSync(bytes(path)).isDirectory(), ['ENOENT'])
export const stat_is_file = path => optional(() => statSync(bytes(path)).isFile(), ['ENOENT'])
export const realpath_opt = path => optional(() =>
  text(realpathSync.native(bytes(path), {encoding:'buffer'})), ['ENOENT'])
export const readlink_opt = path => optional(() =>
  text(readlinkSync(bytes(path), 'buffer')), ['ENOENT', 'EINVAL'])
export const remove_tree = path => attempt(() => rmSync(bytes(path), {recursive:true, force:true}))
export const temp_dir = prefix => attempt(() => {
  if (prefix.includes('/') || prefix.includes('\0')) throw Error('Invalid temporary directory prefix')
  const root = realpathSync.native(tmpdir())
  return encode(mkdtempSync((root.endsWith('/') ? root : root + '/') + decode(prefix)))
})
export const temp_dir_in = (dir, prefix) => attempt(() => {
  if (dir.includes('\0') || prefix.includes('/') || prefix.includes('\0'))
    throw Error('Invalid temporary directory prefix')
  const root = realpathSync.native(bytes(dir), { encoding: 'buffer' })
  const sep = root.length === 1 && root[0] === 0x2f ? Buffer.alloc(0) : Buffer.from('/')
  return text(mkdtempSync(Buffer.concat([root, sep, bytes(prefix)]), { encoding: 'buffer' }))
})
export function temp_file(data) {
  return attempt(() => {
    const path = join(realpathSync.native(tmpdir()), 'stag-' + randomBytes(16).toString('hex'))
    const fd = openSync(path, 'wx', 0o600)
    try {
      try { writeFileSync(fd, bytes(data)) } finally { closeSync(fd) }
      return encode(path)
    } catch (e) {
      try { unlinkSync(path) } catch {}
      throw e
    }
  })
}

export function spawn(args, timeout, input, output, error) {
  return attempt(() => {
    const argv = args.$buf.slice(0, args.$len).map(decode)
    if (!argv.length || !argv[0]) throw Error('Expected a non-empty command')
    const opened = []
    try {
      const stdio = [input, output, error].map((stream, i) => {
        if (stream.$tag === 'Inherit') return 'inherit'
        if (stream.$tag === 'Null') return 'ignore'
        if (i === 2 && output.$tag === 'File' && output._0 === stream._0)
          return opened.at(-1)
        const fd = openSync(bytes(stream._0), i ? 'w' : 'r')
        opened.push(fd)
        return fd
      })
      const job = spawnSync(argv[0], argv.slice(1), {stdio, timeout:Number(timeout)})
      if (job.error?.code === 'ETIMEDOUT') return {$tag:'Timed_out'}
      if (job.error) throw job.error
      if (job.status !== null) return {$tag:'Exited', _0:BigInt(job.status)}
      const signal = constants.signals[job.signal]
      if (signal === undefined) throw Error('Unknown child signal: ' + job.signal)
      return {$tag:'Signaled', _0:BigInt(signal)}
    } finally {
      for (const fd of opened) closeSync(fd)
    }
  })
}

export function resolve_bare_js_import_url(_node, base, spec) {
  return attempt(() => {
    if (base.includes('\0') || spec.includes('\0')) throw Error('Invalid JS import')
    const name = decode(spec)
    if (isBuiltin(name)) return spec
    try {
      const file = createRequire(resolve(decode(base), 'package.json')).resolve(name)
      return encode(isBuiltin(file) ? file : pathToFileURL(realpathSync.native(file)).href)
    } catch { return spec }
  })
}

export const cpu_count = () =>
  BigInt(Math.max(1, typeof availableParallelism === 'function' ? availableParallelism() : cpus().length))
export const pid = () => BigInt(process.pid)
export const process_id = id => id

function fromList(xs) {
  const out = []
  let cur = xs
  while (cur.$tag === 'Cons') {
    const [head, tail] = cur._0.$box
    out.push(head)
    cur = tail
  }
  return out
}

function toStagOutcome(outcome) {
  if (outcome.kind === 'exited') return { $tag: 'Exited', _0: BigInt(outcome.code) }
  if (outcome.kind === 'signaled') return { $tag: 'Signaled', _0: BigInt(outcome.signal) }
  return { $tag: 'Timed_out' }
}

const COORDINATOR_CODE = `
'use strict';
const loadBuiltin = m => (typeof require === 'function' ? require(m) : process.getBuiltinModule(m));
const { workerData } = loadBuiltin('node:worker_threads');
const { spawn } = loadBuiltin('node:child_process');
const { open, closeSync, writeFileSync } = loadBuiltin('node:fs');
const { constants } = loadBuiltin('node:os');

const { port, sab, heartbeatMs } = workerData;
const ctrl = new Int32Array(sab);
const MAX_TIMEOUT_MS = 0x7fffffff;

const procs = new Map();
const procWaiters = [];
let pendingOps = 0;
let hbTimer = null;

function stopHeartbeat() {
  if (hbTimer) { clearInterval(hbTimer); hbTimer = null; }
}

function beginOp() {
  pendingOps++;
  if (!hbTimer) {
    hbTimer = setInterval(() => { Atomics.add(ctrl, 3, 1); }, heartbeatMs);
    hbTimer.unref();
  }
}

function reply(msg) {
  if (pendingOps > 0) pendingOps--;
  if (pendingOps === 0) stopHeartbeat();
  Atomics.add(ctrl, 3, 1);
  port.postMessage(msg);
  Atomics.add(ctrl, 0, 1);
  Atomics.notify(ctrl, 0, 1);
}

function safeKillChild(entry) {
  if (entry && entry.outcome === null && entry.child &&
      entry.child.exitCode === null && entry.child.signalCode === null) {
    try { entry.signal('SIGKILL'); } catch {}
  }
}

let shuttingDown = false;

function killAllLiveChildrenSync() {
  stopHeartbeat();
  for (const w of procWaiters.splice(0)) {
    w.done = true;
    if (w.timer) w.timer.cancel();
  }
  for (const entry of procs.values()) {
    safeKillChild(entry);
  }
  procs.clear();
}

function fatalShutdown(err) {
  if (shuttingDown) return;
  shuttingDown = true;
  stopHeartbeat();
  for (const w of procWaiters.splice(0)) {
    w.done = true;
    if (w.timer) w.timer.cancel();
  }
  const live = [];
  for (const entry of procs.values()) {
    if (entry && entry.outcome === null && entry.child &&
        entry.child.exitCode === null && entry.child.signalCode === null) {
      live.push(entry);
      safeKillChild(entry);
    }
  }
  let finished = false;
  const done = () => {
    if (finished) return;
    finished = true;
    procs.clear();
    if (err !== null) {
      try {
        port.postMessage({ ok: false, error: (err && (err.code || err.message)) || String(err) });
      } catch {}
    }
    Atomics.store(ctrl, 1, 1);
    Atomics.add(ctrl, 0, 1);
    Atomics.notify(ctrl, 0, 1);
    Atomics.notify(ctrl, 1, 1);
    Atomics.notify(ctrl, 2, 1);
    try { port.close(); } catch {}
    process.exit(1);
  };
  if (live.length === 0) {
    done();
    return;
  }
  let remaining = live.length;
  const reapTimer = setTimeout(done, 250);
  const onReaped = () => {
    if (--remaining <= 0) {
      clearTimeout(reapTimer);
      done();
    }
  };
  for (const entry of live) {
    if (entry.outcome !== null || entry.child.exitCode !== null || entry.child.signalCode !== null) {
      onReaped();
    } else {
      entry.child.once('exit', onReaped);
    }
  }
}

process.on('uncaughtException', err => {
  fatalShutdown(err);
});

process.on('unhandledRejection', err => {
  fatalShutdown(err);
});

process.on('exit', () => {
  killAllLiveChildrenSync();
  Atomics.store(ctrl, 1, 1);
  Atomics.add(ctrl, 0, 1);
  Atomics.notify(ctrl, 0, 1);
  Atomics.notify(ctrl, 1, 1);
  Atomics.notify(ctrl, 2, 1);
});

function armDeadlineTimer(totalMs, onExpire) {
  let timer = null;
  let cancelled = false;
  const deadlineNs = process.hrtime.bigint() + BigInt(Math.trunc(totalMs)) * 1_000_000n;
  function schedule(initial) {
    if (cancelled) return;
    const remNs = deadlineNs - process.hrtime.bigint();
    if (remNs <= 0n) {
      if (initial) {
        timer = setTimeout(() => {
          timer = null;
          if (!cancelled) onExpire();
        }, 0);
      } else {
        timer = null;
        onExpire();
      }
      return;
    }
    const remMs = Number((remNs + 999_999n) / 1_000_000n);
    const step = remMs > MAX_TIMEOUT_MS ? MAX_TIMEOUT_MS : remMs;
    timer = setTimeout(() => schedule(false), step);
  }
  schedule(true);
  return {
    cancel() {
      cancelled = true;
      if (timer) { clearTimeout(timer); timer = null; }
    }
  };
}

function makeOutcome(code, signal) {
  if (code !== null) return { kind: 'exited', code };
  const sig = constants.signals[signal];
  return { kind: 'signaled', signal: sig !== undefined ? sig : 9 };
}

function notifyProcWaiters() {
  for (let i = procWaiters.length - 1; i >= 0; i--) {
    const w = procWaiters[i];
    if (w.done) continue;
    for (const id of w.ids) {
      const p = procs.get(id);
      if (p && p.outcome !== null) {
        procs.delete(id);
        w.finish({ ok: true, found: true, id, outcome: p.outcome });
        return;
      }
    }
  }
}

function handleSpawnAsync(cmd) {
  const opened = [];
  const stdio = [null, null, null];
  let finished = false;
  const closeOpened = () => {
    while (opened.length) {
      const fd = opened.pop();
      try { closeSync(fd); } catch {}
    }
  };
  const fail = err => {
    closeOpened();
    if (!finished) {
      finished = true;
      reply({ ok: false, error: (err && (err.code || err.message)) || String(err) });
    }
  };
  const doSpawn = () => {
    let child;
    try {
      const opts = { stdio, detached: process.platform !== 'win32' };
      if (cmd.env && cmd.env.length > 0) {
        const childEnv = Object.assign(Object.create(null), process.env);
        for (const [k, v] of cmd.env) {
          if (process.platform === 'win32') {
            for (const key of Object.keys(childEnv)) {
              if (key.toUpperCase() === k.toUpperCase()) delete childEnv[key];
            }
          }
          if (v === null) delete childEnv[k];
          else childEnv[k] = v;
        }
        opts.env = childEnv;
      }
      child = spawn(cmd.argv[0], cmd.argv.slice(1), opts);
    } catch (err) {
      fail(err);
      return;
    }
    const id = cmd.id;
    // Keep signalling inside the coordinator while libuv owns the live child.
    const signal = process.platform === 'win32'
      ? sig => child.kill(sig)
      : sig => process.kill(-child.pid, sig);
    const entry = { id, child, signal, outcome: null, spawned: false, lastSignalError: null };
    procs.set(id, entry);
    child.once('exit', (code, signal) => {
      entry.outcome = makeOutcome(code, signal);
      notifyProcWaiters();
    });
    child.on('error', err => {
      if (!entry.spawned) {
        procs.delete(id);
        fail(err);
      } else {
        // Post-spawn signal errors (e.g. EPERM from child.kill) must NOT drop
        // ownership of the still-running ChildProcess handle.
        entry.lastSignalError = err;
      }
    });
    child.once('spawn', () => {
      closeOpened();
      if (finished) {
        safeKillChild(entry);
        procs.delete(id);
        return;
      }
      entry.spawned = true;
      if (cmd.failAfterSpawn) {
        if (cmd.failPidFile && typeof child.pid === 'number') {
          writeFileSync(cmd.failPidFile, String(child.pid));
        }
        throw new Error('simulated post-spawn failure');
      }
      finished = true;
      reply({ ok: true, id });
    });
  };
  const openStep = i => {
    if (i === 3) { doSpawn(); return; }
    const s = cmd.stdio[i];
    if (s.kind === 'inherit') { stdio[i] = 'inherit'; openStep(i + 1); return; }
    if (s.kind === 'null') { stdio[i] = 'ignore'; openStep(i + 1); return; }
    if (i === 2 && cmd.stdio[1].kind === 'file' && cmd.stdio[1].path === s.path) {
      stdio[2] = stdio[1];
      openStep(i + 1);
      return;
    }
    try {
      open(Buffer.from(s.path, 'latin1'), i ? 'w' : 'r', (err, fd) => {
        if (err) { fail(err); return; }
        opened.push(fd);
        stdio[i] = fd;
        openStep(i + 1);
      });
    } catch (err) {
      fail(err);
    }
  };
  openStep(0);
}

function handleWaitAny(cmd) {
  const { ids, timeoutMs } = cmd;
  if (ids.length === 0) {
    reply({ ok: true, found: false });
    return;
  }
  for (const id of ids) {
    if (!procs.has(id)) {
      reply({ ok: false, error: 'EINVAL' });
      return;
    }
  }
  for (const id of ids) {
    const p = procs.get(id);
    if (p.outcome !== null) {
      procs.delete(id);
      reply({ ok: true, found: true, id, outcome: p.outcome });
      return;
    }
  }
  if (timeoutMs === 0) {
    reply({ ok: true, found: false });
    return;
  }
  const waiter = { ids, timer: null, done: false, finish: null };
  waiter.finish = res => {
    if (waiter.done) return;
    waiter.done = true;
    if (waiter.timer) { waiter.timer.cancel(); waiter.timer = null; }
    const idx = procWaiters.indexOf(waiter);
    if (idx !== -1) procWaiters.splice(idx, 1);
    reply(res);
  };
  procWaiters.push(waiter);
  if (timeoutMs > 0) {
    waiter.timer = armDeadlineTimer(timeoutMs, () => waiter.finish({ ok: true, found: false }));
  }
}

function handleKillProcess(cmd) {
  const p = procs.get(cmd.id);
  if (!p) {
    reply({ ok: false, error: 'ESRCH' });
    return;
  }
  if (p.outcome === null && p.child.exitCode === null && p.child.signalCode === null) {
    p.lastSignalError = null;
    let ok = false;
    try {
      ok = p.signal('SIGKILL');
    } catch (err) {
      p.lastSignalError = err;
      ok = false;
    }
    if (!ok && p.outcome === null && p.child.exitCode === null && p.child.signalCode === null) {
      const err = p.lastSignalError;
      if (!err || err.code !== 'ESRCH') {
        reply({ ok: false, error: (err && (err.code || err.message)) || 'kill failed' });
        return;
      }
    }
  }
  reply({ ok: true });
}

function handleTestFailNextKillEperm(cmd) {
  const p = procs.get(cmd.id);
  if (!p) { reply({ ok: false, error: 'ESRCH' }); return; }
  const origKill = p.signal;
  p.signal = () => {
    p.signal = origKill;
    const err = Object.assign(new Error('EPERM'), { code: 'EPERM' });
    p.child.emit('error', err);
    return false;
  };
  reply({ ok: true });
}

port.on('message', cmd => {
  if (cmd.op === 'abort') {
    fatalShutdown(null);
    return;
  }
  beginOp();
  try {
    switch (cmd.op) {
      case 'spawn_async': handleSpawnAsync(cmd); break;
      case 'wait_any': handleWaitAny(cmd); break;
      case 'kill_process': handleKillProcess(cmd); break;
      case '_test_fail_next_kill_eperm': handleTestFailNextKillEperm(cmd); break;
      case 'shutdown':
        for (const w of procWaiters.splice(0)) {
          w.done = true;
          if (w.timer) w.timer.cancel();
        }
        stopHeartbeat();
        reply({ ok: true });
        port.close();
        break;
      default:
        reply({ ok: false, error: 'Unknown coordinator op' });
    }
  } catch (err) {
    reply({ ok: false, error: (err && (err.code || err.message)) || String(err) });
  }
});

Atomics.store(ctrl, 2, 1);
Atomics.notify(ctrl, 2, 1);
`

let nextProcId = 1
let coordinatorState = null
let activeCoordHandles = 0

function readTimingEnv(name, fallback, minVal, maxVal) {
  const raw = process.env[name]
  if (!raw) return fallback
  const n = Number.parseInt(raw, 10)
  if (!Number.isFinite(n)) return fallback
  return Math.max(minVal, Math.min(maxVal, n))
}

// Cooperative/best-effort coordinator teardown: async I/O keeps the coordinator
// responsive in normal operation so `{ op: 'abort' }` can kill and reap live
// ChildProcess handles before exit. Forced `worker.terminate()` after 400ms
// cannot run JS cleanup handlers inside a wedged worker thread.
function resetDeadCoordinator(st) {
  if (!st) return
  if (coordinatorState === st) coordinatorState = null
  activeCoordHandles = 0
  if (Atomics.load(st.ctrl, 1) === 0) {
    try {
      st.port.postMessage({ op: 'abort' })
      Atomics.wait(st.ctrl, 1, 0, 400)
    } catch {}
  }
  try { st.port.close() } catch {}
  try { st.worker.terminate() } catch {}
}

function ensureCoordinator() {
  if (coordinatorState) return coordinatorState
  const heartbeatMs = readTimingEnv('STAG_HOST_NODE_HEARTBEAT_MS', 500, 10, 5000)
  const stallMs = readTimingEnv('STAG_HOST_NODE_STALL_MS', 5000, 50, 60000)
  const sab = new SharedArrayBuffer(16)
  const ctrl = new Int32Array(sab)
  const { port1, port2 } = new MessageChannel()
  const worker = new Worker(COORDINATOR_CODE, {
    eval: true,
    workerData: { port: port2, sab, heartbeatMs },
    transferList: [port2],
  })
  worker.unref()
  port1.unref()
  const st = { worker, port: port1, ctrl, stopping: false, heartbeatMs, stallMs }
  worker.on('error', () => {
    Atomics.store(ctrl, 1, 1)
    Atomics.add(ctrl, 0, 1)
    Atomics.notify(ctrl, 0, 1)
    Atomics.notify(ctrl, 1, 1)
    Atomics.notify(ctrl, 2, 1)
  })
  worker.on('exit', () => {
    if (!st.stopping) {
      Atomics.store(ctrl, 1, 1)
      Atomics.add(ctrl, 0, 1)
      Atomics.notify(ctrl, 0, 1)
      Atomics.notify(ctrl, 1, 1)
      Atomics.notify(ctrl, 2, 1)
    }
  })
  const startDeadline = process.hrtime.bigint() + 3_000_000_000n
  while (Atomics.load(ctrl, 2) === 0) {
    if (Atomics.load(ctrl, 1) !== 0) break
    const remNs = startDeadline - process.hrtime.bigint()
    if (remNs <= 0n) break
    const waitMs = Number((remNs + 999_999n) / 1_000_000n)
    Atomics.wait(ctrl, 2, 0, Math.min(waitMs, 50))
  }
  if (Atomics.load(ctrl, 2) !== 1 || Atomics.load(ctrl, 1) !== 0) {
    resetDeadCoordinator(st)
    throw Error('Coordinator worker failed to start')
  }
  coordinatorState = st
  return coordinatorState
}

function coordCall(cmd) {
  const st = ensureCoordinator()
  if (Atomics.load(st.ctrl, 1) !== 0) {
    resetDeadCoordinator(st)
    throw Error('Coordinator worker is no longer running')
  }
  const seq = Atomics.load(st.ctrl, 0)
  let lastHb = Atomics.load(st.ctrl, 3)
  let lastHbNs = process.hrtime.bigint()
  const stallNs = BigInt(st.stallMs) * 1_000_000n
  const sliceMs = Math.min(1000, Math.max(25, Math.floor(st.stallMs / 2)))
  st.port.postMessage(cmd)
  while (Atomics.load(st.ctrl, 0) === seq) {
    if (Atomics.load(st.ctrl, 1) !== 0) break
    Atomics.wait(st.ctrl, 0, seq, sliceMs)
    if (Atomics.load(st.ctrl, 0) !== seq || Atomics.load(st.ctrl, 1) !== 0) break
    const hb = Atomics.load(st.ctrl, 3)
    const now = process.hrtime.bigint()
    if (hb !== lastHb) {
      lastHb = hb
      lastHbNs = now
    } else if (now - lastHbNs > stallNs) {
      resetDeadCoordinator(st)
      throw Error('Coordinator worker stopped responding')
    }
  }
  const msg = receiveMessageOnPort(st.port)
  if (Atomics.load(st.ctrl, 1) !== 0) {
    resetDeadCoordinator(st)
    if (msg && msg.message && msg.message.ok === false) throw Error(msg.message.error)
    throw Error('Coordinator worker terminated unexpectedly')
  }
  if (!msg) throw Error('Coordinator channel closed unexpectedly')
  return msg.message
}

function maybeStopCoordinator() {
  if (activeCoordHandles <= 0 && coordinatorState) {
    activeCoordHandles = 0
    const st = coordinatorState
    st.stopping = true
    try {
      if (Atomics.load(st.ctrl, 1) === 0) {
        const seq = Atomics.load(st.ctrl, 0)
        st.port.postMessage({ op: 'shutdown' })
        Atomics.wait(st.ctrl, 0, seq, 1000)
        receiveMessageOnPort(st.port)
      }
    } catch {}
    try { st.port.close() } catch {}
    st.worker.terminate()
    coordinatorState = null
  }
}

function clampTimeoutMs(timeoutMs) {
  if (timeoutMs < 0n) return -1
  if (timeoutMs === 0n) return 0
  const maxSafe = BigInt(Number.MAX_SAFE_INTEGER)
  return Number(timeoutMs > maxSafe ? maxSafe : timeoutMs)
}

function encodeStdioSpec(stream) {
  if (stream.$tag === 'Inherit') return { kind: 'inherit' }
  if (stream.$tag === 'Null') return { kind: 'null' }
  return { kind: 'file', path: stream._0 }
}

function spawnAsyncWithEnv(args, env, input, output, error) {
  return attempt(() => {
    const rawArgs = args.$buf.slice(0, args.$len)
    if (!rawArgs.length || !rawArgs[0]) throw Error('Expected a non-empty command')
    for (const a of rawArgs) {
      if (a.includes('\0')) throw Error('EINVAL')
    }
    const argv = rawArgs.map(decode)
    for (const s of [input, output, error]) {
      if (s.$tag === 'File' && s._0.includes('\0')) throw Error('EINVAL')
    }
    const id = nextProcId++
    const res = coordCall({
      op: 'spawn_async',
      id,
      argv,
      env,
      stdio: [encodeStdioSpec(input), encodeStdioSpec(output), encodeStdioSpec(error)],
    })
    if (!res.ok) {
      maybeStopCoordinator()
      throw Error(res.error)
    }
    activeCoordHandles++
    return BigInt(res.id)
  })
}

export function spawn_async(args, input, output, error) {
  return spawnAsyncWithEnv(args, null, input, output, error)
}

export function spawn_async_env(args, envList, input, output, error) {
  return spawnWithOverrides(args, envList, input, output, error, v => v)
}

export function spawn_async_env_delta(args, envList, input, output, error) {
  return spawnWithOverrides(args, envList, input, output, error, v => v.$tag === 'None' ? null : v._0)
}

function spawnWithOverrides(args, envList, input, output, error, value) {
  return attempt(() => {
    const env = []
    for (const pair of fromList(envList)) {
      const [k, raw] = pair
      const v = value(raw)
      if (!k || k.includes('\0') || k.includes('=') || v?.includes('\0')) throw Error('EINVAL')
      env.push([decode(k), v === null ? null : decode(v)])
    }
    const res = spawnAsyncWithEnv(args, env.length > 0 ? env : null, input, output, error)
    if (res.$tag === 'Error') throw Error(res._0)
    return res._0
  })
}

export function wait_any(procs, timeoutMs) {
  return attempt(() => {
    const ids = fromList(procs).map(id => Number(id))
    if (ids.length === 0) return { $tag: 'None' }
    if (!coordinatorState) throw Error('EINVAL')
    const res = coordCall({ op: 'wait_any', ids, timeoutMs: clampTimeoutMs(timeoutMs) })
    if (!res.ok) throw Error(res.error)
    if (!res.found) return { $tag: 'None' }
    activeCoordHandles--
    maybeStopCoordinator()
    return { $tag: 'Some', _0: [BigInt(res.id), toStagOutcome(res.outcome)] }
  })
}

export function kill_process(id) {
  return attempt(() => {
    if (!coordinatorState) throw Error('ESRCH')
    const res = coordCall({ op: 'kill_process', id: Number(id) })
    if (!res.ok) throw Error(res.error)
  })
}

export function _testAbortCoordinator() {
  resetDeadCoordinator(coordinatorState)
}

export function _testSpawnFailAfterSpawn(args, input, output, error, failPidFile) {
  return attempt(() => {
    const rawArgs = args.$buf.slice(0, args.$len)
    const argv = rawArgs.map(decode)
    const id = nextProcId++
    const res = coordCall({
      op: 'spawn_async',
      id,
      argv,
      stdio: [encodeStdioSpec(input), encodeStdioSpec(output), encodeStdioSpec(error)],
      failAfterSpawn: true,
      failPidFile,
    })
    if (!res.ok) {
      maybeStopCoordinator()
      throw Error(res.error)
    }
    activeCoordHandles++
    return BigInt(res.id)
  })
}

export function _testFailNextKillEperm(id) {
  return attempt(() => {
    if (!coordinatorState) throw Error('ESRCH')
    const res = coordCall({ op: '_test_fail_next_kill_eperm', id: Number(id) })
    if (!res.ok) throw Error(res.error)
  })
}
