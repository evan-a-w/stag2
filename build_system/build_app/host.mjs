import { jitInputs } from '../../cli/driver/native.mjs'
import { spawnSync } from 'node:child_process'
import { tmpdir } from 'node:os'
import { chmodSync, closeSync, openSync, readFileSync, lstatSync, mkdirSync, mkdtempSync, readdirSync,
  readlinkSync, realpathSync, renameSync, rmSync, statSync, writeFileSync } from 'node:fs'
import { dirname, isAbsolute, relative, resolve, sep } from 'node:path'
import { createRequire, isBuiltin } from 'node:module'
import { fileURLToPath, pathToFileURL } from 'node:url'
import { isUtf8 } from 'node:buffer'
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

const coordScriptPath = fileURLToPath(new URL('./js_test_coord.mjs', import.meta.url))
const workerScriptPath = fileURLToPath(new URL('./js_test_worker.mjs', import.meta.url))

let cachedSelfDigest = null

export function selfDigest() {
  if (cachedSelfDigest !== null) return cachedSelfDigest
  if (!process.argv[1]) {
    cachedSelfDigest = ''
    return ''
  }
  try {
    const h = createHash('sha256')
    for (const file of [
      process.argv[1],
      fileURLToPath(import.meta.url),
      coordScriptPath,
      workerScriptPath
    ]) {
      h.update(readFileSync(file))
      h.update(Buffer.from([0]))
    }
    cachedSelfDigest = h.digest('hex')
    return cachedSelfDigest
  } catch {
    cachedSelfDigest = ''
    return ''
  }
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
    const tmpPath = bytes(`${dir}/.${process.pid}-${randomBytes(8).toString('hex')}.tmp`)
    try {
      writeFileSync(tmpPath, bytes(contents), { flag: 'wx' })
      renameSync(tmpPath, target)
    } finally {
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

function decodeUtf8Path(path) {
  const raw = Buffer.isBuffer(path) ? path : bytes(path)
  if (!isUtf8(raw)) throw Error('ES modules require a UTF-8 path')
  return raw.toString()
}

function canonicalJsPath(file) {
  return decodeUtf8Path(realpathSync.native(file, { encoding: 'buffer' }))
}

function fromDirectory(dir, path) {
  // path.join and path.resolve collapse '..' before following symlinks.
  return isAbsolute(path) || !dir ? path : dir + sep + path
}

function resolveExternal(base, spec) {
  if (/^(node|file|http|https|data):/.test(spec)) return { kind: 'url', spec }
  if (spec.startsWith('pkg:')) return { kind: 'bare', name: spec.slice(4), baseDir: decodeUtf8Path(base) }
  const baseDir = decodeUtf8Path(base)
  const specText = decodeUtf8Path(spec)
  const file = fromDirectory(baseDir, specText)
  const info = statSync(file, { throwIfNoEntry: false })
  if (!info && !/^(\/|\.\.?\/)|\.(mjs|js|cjs)$/.test(specText)) {
    return { kind: 'bare', name: specText, baseDir }
  }
  if (!info?.isFile()) throw Error('Expected an external module file')
  return { kind: 'file', file: canonicalJsPath(file) }
}

function outputDirectory(output) {
  let file = decodeUtf8Path(output)
  // Ask the filesystem to resolve existing paths and diagnose cycles.
  // A link to a new output has no realpath until the compiler writes it.
  try {
    return dirname(canonicalJsPath(file))
  } catch (error) {
    if (error.code !== 'ENOENT') throw error
  }
  // A link can change after realpath reports ENOENT. Bound this fallback
  // even if the directory is changing continuously.
  for (let hops = 0; hops < 64; ++hops) {
    if (!lstatSync(file, { throwIfNoEntry: false })?.isSymbolicLink()) {
      return canonicalJsPath(dirname(file))
    }
    file = fromDirectory(dirname(file), decodeUtf8Path(readlinkSync(file, 'buffer')))
  }
  throw Object.assign(Error('Too many symbolic links'), { code: 'ELOOP' })
}

export function jsImport(base, output, spec) {
  return attempt(() => {
    const res = resolveExternal(base, spec)
    if (res.kind === 'url') return res.spec
    if (res.kind === 'bare') return res.name
    const dir = outputDirectory(output)
    const rel = relative(dir, res.file).split('/').map(encodeURIComponent).join('/')
    return rel.startsWith('../') ? rel : './' + rel
  })
}

export function jsImportUrl(base, spec) {
  return attempt(() => {
    const res = resolveExternal(base, spec)
    if (res.kind === 'url') return res.spec
    if (res.kind === 'file') return pathToFileURL(res.file).href
    if (isBuiltin(res.name)) return res.name
    try {
      const req = createRequire(resolve(res.baseDir, 'package.json'))
      const resolved = req.resolve(res.name)
      return isBuiltin(resolved) ? resolved : pathToFileURL(realpathSync.native(resolved)).href
    } catch {
      return res.name
    }
  })
}

function list(items) {
  return items.reduceRight((tail, head) => ({
    $tag: 'Cons', _0: { $box: [head, tail] }
  }), { $tag: 'Nil' })
}

export function runJit(modules, timeoutMs, inputs) {
  return attempt(() => {
    const {STAG2_JIT: worker, STAG2_RUNTIME: runtime} = process.env
    if (!worker) throw Error('Set STAG2_JIT to the worker executable')
    const runtimeArg = runtime || '--no-runtime'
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
      const protocol = resolve(dir, 'events')
      const fd = openSync(output, 'wx')
      let job
      try {
        job = spawnSync(worker, ['--offsets', '--events', protocol, ...jitInputs(inputs, dir), runtimeArg, ...files], {
          stdio: ['ignore', fd, 'pipe'], timeout: Number(timeoutMs), maxBuffer: 64 * 1024 * 1024
        })
      } finally {
        closeSync(fd)
      }
      if (job.error) throw job.error
      if (job.status !== 0) throw Error('LLVM JIT failed: ' + (job.signal ?? job.stderr.toString().slice(-2000)))
      if (job.stderr.length) process.stderr.write(job.stderr)
      const log = readFileSync(protocol, 'utf8')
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
        if (done && Number(done[2]) > at)
          throw Error('Unexpected guest output after the last test checkpoint (check C destructors)')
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

export function runJsBundle(source, suiteCount, jobs, isolate, timeoutMs) {
  return attempt(() => {
    const total = Number(suiteCount)
    if (!Number.isFinite(total) || total <= 0) return list([])
    const suiteTimeoutMs = Number(timeoutMs)
    const dir = mkdtempSync(resolve(tmpdir(), 'stag2-js-bundle-'))
    try {
      const bundle = resolve(dir, 'bundle.mjs')
      writeFileSync(bundle, bytes(source))
      const tasks = Array.from({ length: total }, (_, i) => ({
        idx: i,
        out: resolve(dir, `out_${i}.json`)
      }))
      const stackFlags = collectStackFlags()
      const requested = Number(jobs)
      const workerCount = Math.max(1, Math.min(Number.isFinite(requested) ? requested : 1, total))
      const spec = resolve(dir, 'coord.json')
      writeFileSync(spec, JSON.stringify({
        execPath: process.execPath,
        stackFlags,
        worker: workerScriptPath,
        bundle,
        tasks,
        workerCount,
        isolate: Boolean(isolate),
        suiteTimeoutMs
      }), 'utf8')
      // The coordinator enforces each deadline. Its watchdog must allow
      // uneven task lengths, including the last worker's shutdown.
      const overallTimeoutMs = total * (suiteTimeoutMs + 10000) + 60000
      const job = spawnSync(process.execPath, [coordScriptPath, spec], {
        stdio: ['ignore', 'ignore', 'pipe'], timeout: overallTimeoutMs, maxBuffer: 64 * 1024 * 1024
      })
      if (job.error) throw job.error
      if (job.status !== 0) {
        const stderrText = job.stderr.toString('utf8').trim()
        const status = job.signal ? `signal ${job.signal}` : `exit ${job.status}`
        throw Error(
          stderrText
            ? `JS test runner failed (${status}): ${stderrText.slice(-2000)}`
            : `JS test runner failed (${status})`
        )
      }
      if (job.stderr.length > 0) process.stderr.write(job.stderr)
      const results = new Array(total)
      for (const task of tasks) {
        const evs = JSON.parse(readFileSync(task.out, 'utf8'))
        if (!Array.isArray(evs)) throw Error('Missing JS test result for suite ' + task.idx)
        results[task.idx] = list(evs.map(([id, chunk]) => [BigInt(id), chunk]))
      }
      return list(results)
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
}
