import { spawnSync } from 'node:child_process'
import { tmpdir, constants } from 'node:os'
import { readSync, writeSync, chmodSync, closeSync, openSync, lstatSync, mkdirSync, mkdtempSync, readdirSync,
  readlinkSync, realpathSync, renameSync, rmSync, statSync, unlinkSync, writeFileSync } from 'node:fs'
import { resolve, join } from 'node:path'
import { createRequire, isBuiltin } from 'node:module'
import { fileURLToPath, pathToFileURL } from 'node:url'
import { createHash, randomBytes } from 'node:crypto'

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

export const is_darwin = () => process.platform === 'darwin'
export const host_js_files = () => list([encode(fileURLToPath(import.meta.url))])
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
