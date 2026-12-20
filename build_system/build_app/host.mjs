import { spawnSync } from 'node:child_process'
import { tmpdir } from 'node:os'
import { chmodSync, closeSync, openSync, readFileSync, lstatSync, mkdirSync, mkdtempSync, readdirSync,
  realpathSync, renameSync, rmSync, statSync, writeFileSync } from 'node:fs'
import { dirname, relative, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { isUtf8 } from 'node:buffer'
import { createHash } from 'node:crypto'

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

let cachedSelfDigest = null

export function selfDigest() {
  if (cachedSelfDigest !== null) return cachedSelfDigest
  const h = createHash('sha256')
  if (process.argv[1]) {
    h.update(readFileSync(process.argv[1]))
  }
  h.update(Buffer.from([0]))
  h.update(readFileSync(fileURLToPath(import.meta.url)))
  cachedSelfDigest = h.digest('hex')
  return cachedSelfDigest
}

export function readOptional(path) {
  try {
    return { $tag: 'Some', _0: text(readFileSync(bytes(path))) }
  } catch {
    return { $tag: 'None' }
  }
}

export function writeCache(path, contents) {
  try {
    const target = bytes(path)
    const slash = path.lastIndexOf('/')
    const dir = slash >= 0 ? path.slice(0, slash) : '.'
    mkdirSync(bytes(dir), { recursive: true })
    const v1Idx = path.lastIndexOf('/v1/')
    const tmpDir = v1Idx >= 0 ? path.slice(0, v1Idx) + '/tmp' : dir
    mkdirSync(bytes(tmpDir), { recursive: true })
    const rand = `${process.pid}-${Date.now()}-${Math.random().toString(36).slice(2)}`
    const tmpPath = bytes(`${tmpDir}/${rand}.tmp`)
    try {
      writeFileSync(tmpPath, bytes(contents), { flag: 'wx' })
      renameSync(tmpPath, target)
    } catch {
      try { rmSync(tmpPath, { force: true }) } catch {}
    }
  } catch {}
}

export function envVar(name) {
  const v = process.env[name]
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
  return attempt(() => rmSync(bytes(path), { force: true }))
}

export function atomicWrite(path, contents) {
  return attempt(() => {
    const target = bytes(path)
    const info = lstatSync(target, { throwIfNoEntry: false })
    if (info && !info.isFile()) throw Error('Expected a regular file')
    const prefix = path.slice(0, path.lastIndexOf('/') + 1) + '.stag-'
    const dir = mkdtempSync(bytes(prefix), { encoding: 'buffer' })
    try {
      const temp = Buffer.concat([dir, Buffer.from('/new')])
      writeFileSync(temp, bytes(contents), { flag: 'wx' })
      if (info) chmodSync(temp, info.mode & 0o777)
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

export function jsImport(base, output, spec) {
  return attempt(() => {
    if (/^(node|file|http|https|data):/.test(spec)) return spec
    if (spec.startsWith('pkg:')) return spec.slice(4)
    function decode(path) {
      const raw = bytes(path)
      if (!isUtf8(raw)) throw Error('ES modules require a UTF-8 path')
      return raw.toString()
    }
    const file = resolve(decode(base), decode(spec))
    const info = statSync(file, { throwIfNoEntry: false })
    if (!info && !/^(\/|\.\.?\/)|\.(mjs|js|cjs)$/.test(spec)) return spec
    if (!info?.isFile()) throw Error('Expected an external module file')
    const dir = realpathSync.native(dirname(resolve(decode(output))))
    const rel = relative(dir, realpathSync.native(file)).split('/').map(encodeURIComponent).join('/')
    return rel.startsWith('../') ? rel : './' + rel
  })
}

function list(items) {
  return items.reduceRight((tail, head) => ({
    $tag: 'Cons', _0: { $box: [head, tail] }
  }), { $tag: 'Nil' })
}

export function runJit(modules) {
  return attempt(() => {
    const {STAG2_JIT: worker, STAG2_RUNTIME: runtime} = process.env
    if (!worker || !runtime) throw Error('Set STAG2_JIT and STAG2_RUNTIME to the worker and runtime archive')
    const dir = mkdtempSync(resolve(tmpdir(), 'stag2-jit-'))
    try {
      const files = []
      while (modules.$tag === 'Cons') {
        const [ir, next] = modules._0.$box
        const file = resolve(dir, files.length + '.ll')
        writeFileSync(file, bytes(ir))
        files.push(file)
        modules = next
      }
      if (!files.length) return list([])
      const output = resolve(dir, 'output')
      const fd = openSync(output, 'wx')
      let job
      try {
        job = spawnSync(worker, ['--offsets', runtime, ...files], {
          stdio: ['ignore', fd, 'pipe'], timeout: 120000, maxBuffer: 64 * 1024 * 1024
        })
      } finally {
        closeSync(fd)
      }
      if (job.error) throw job.error
      const log = job.stderr.toString()
      if (job.status !== 0) throw Error('LLVM JIT failed: ' + (job.signal ?? log.slice(-2000)))
      if (statSync(output).size > 64 * 1024 * 1024) throw Error('JIT output exceeds 64 MiB')
      const data = readFileSync(output)
      let at = 0
      const suites = []
      let events = []
      for (const line of log.trimEnd().split('\n')) {
        const hit = /^checkpoint (-?\d+) (\d+)$/.exec(line)
        if (hit) {
          const end = Number(hit[2])
          if (end < at || end > data.length) throw Error('Invalid JIT checkpoint')
          events.push([BigInt(hit[1]), text(data.subarray(at, end))])
          at = end
          continue
        }
        const done = /^case (\d+) compile_us \d+ run_us \d+ status 0 stdout_end (\d+)$/.exec(line)
        if (!done || Number(done[1]) !== suites.length || Number(done[2]) !== at)
          throw Error('Unexpected JIT response: ' + line)
        suites.push(list(events))
        events = []
      }
      if (suites.length !== files.length || events.length || at !== data.length)
        throw Error('Incomplete JIT response')
      return list(suites)
    } finally {
      rmSync(dir, {recursive: true, force: true})
    }
  })
}
