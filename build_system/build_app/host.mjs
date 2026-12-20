import { spawnSync } from 'node:child_process'
import { tmpdir } from 'node:os'
import { chmodSync, closeSync, openSync, readFileSync, lstatSync, mkdirSync, mkdtempSync, readdirSync,
  realpathSync, renameSync, rmSync, statSync, writeFileSync } from 'node:fs'
import { dirname, relative, resolve } from 'node:path'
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

let cachedSelfDigest = null

export function selfDigest() {
  if (cachedSelfDigest !== null) return cachedSelfDigest
  if (!process.argv[1]) {
    cachedSelfDigest = ''
    return ''
  }
  try {
    const h = createHash('sha256')
    h.update(readFileSync(process.argv[1]))
    h.update(Buffer.from([0]))
    h.update(readFileSync(fileURLToPath(import.meta.url)))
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

export function jsImportUrl(base, spec) {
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
    return pathToFileURL(realpathSync.native(file)).href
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
      const fd = openSync(output, 'wx')
      let job
      try {
        job = spawnSync(worker, ['--offsets', runtimeArg, ...files], {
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

function runWorkerPool(dir, worker, workerPrefixArgs, tasks, jobs) {
  const totalCount = tasks.length
  if (totalCount === 0) return list([])
  const stackFlags = collectStackFlags()
  const requested = Number(jobs)
  const workerCount = Math.max(1, Math.min(Number.isFinite(requested) ? requested : 1, totalCount))
  const suiteTimeoutMs = 300000
  const coord = resolve(dir, 'coord.mjs')
  writeFileSync(coord, [
    "import { spawn } from 'node:child_process'",
    "import { readFileSync } from 'node:fs'",
    "const [specPath] = process.argv.slice(2)",
    "const { execPath, stackFlags, worker, prefixArgs, tasks, workerCount, suiteTimeoutMs } = JSON.parse(readFileSync(specPath, 'utf8'))",
    "const children = new Set()",
    "let failed = false",
    "let nextTask = 0",
    "function killAll() {",
    "  for (const child of children) {",
    "    try { child.kill('SIGKILL') } catch {}",
    "  }",
    "}",
    "function fail(message) {",
    "  if (failed) return",
    "  failed = true",
    "  killAll()",
    "  process.stderr.write(message + '\\n')",
    "  process.exit(1)",
    "}",
    "function startWorker() {",
    "  return new Promise((resolveWorker) => {",
    "    const child = spawn(execPath, [...stackFlags, worker, ...prefixArgs], { stdio: ['ignore', 'ignore', 'pipe', 'ipc'] })",
    "    children.add(child)",
    "    const stderrChunks = []",
    "    let stderrLen = 0",
    "    child.stderr.on('data', chunk => {",
    "      if (stderrLen < 65536) { stderrChunks.push(chunk); stderrLen += chunk.length }",
    "    })",
    "    let current = null",
    "    let timer = null",
    "    let finished = false",
    "    const clearTimer = () => { if (timer !== null) { clearTimeout(timer); timer = null } }",
    "    const arm = (label) => {",
    "      clearTimer()",
    "      timer = setTimeout(() => fail('JS test worker timed out (' + label + ')'), suiteTimeoutMs)",
    "    }",
    "    const dispatch = () => {",
    "      if (failed) return",
    "      if (nextTask < tasks.length) {",
    "        current = tasks[nextTask++]",
    "        arm('suite ' + current.idx)",
    "        child.send(current)",
    "      } else {",
    "        current = null",
    "        clearTimer()",
    "        finished = true",
    "        child.send(null)",
    "      }",
    "    }",
    "    arm('startup')",
    "    child.on('message', msg => {",
    "      if (failed) return",
    "      if (msg && msg.ready) { dispatch(); return }",
    "      if (msg && typeof msg.done === 'number') { dispatch(); return }",
    "    })",
    "    child.on('error', err => {",
    "      clearTimer()",
    "      children.delete(child)",
    "      fail(err instanceof Error ? err.message : String(err))",
    "    })",
    "    child.on('close', (code, signal) => {",
    "      clearTimer()",
    "      children.delete(child)",
    "      if (failed) { resolveWorker(); return }",
    "      const stderr = Buffer.concat(stderrChunks)",
    "      if (!finished || code !== 0) {",
    "        fail('JS test worker failed: ' + (signal ?? (stderr.toString().slice(-2000) || ('exit ' + code))))",
    "        return",
    "      }",
    "      if (stderr.length > 0) process.stderr.write(stderr)",
    "      resolveWorker()",
    "    })",
    "  })",
    "}",
    "await Promise.all(Array.from({ length: workerCount }, startWorker))",
    ""
  ].join('\n'))
  const spec = resolve(dir, 'coord.json')
  writeFileSync(spec, JSON.stringify({
    execPath: process.execPath,
    stackFlags,
    worker,
    prefixArgs: workerPrefixArgs,
    tasks,
    workerCount,
    suiteTimeoutMs
  }), 'utf8')
  const overallTimeoutMs = Math.max(300000, Math.ceil(totalCount / workerCount) * (suiteTimeoutMs + 10000) + 60000)
  const job = spawnSync(process.execPath, [coord, spec], {
    stdio: ['ignore', 'ignore', 'pipe'], timeout: overallTimeoutMs, maxBuffer: 64 * 1024 * 1024
  })
  if (job.error) throw job.error
  if (job.status !== 0)
    throw Error(job.signal ? 'JS test runner killed: ' + job.signal : job.stderr.toString().trim() || 'JS test runner failed')
  if (job.stderr.length > 0) process.stderr.write(job.stderr)
  const results = new Array(totalCount)
  for (const task of tasks) {
    const evs = JSON.parse(readFileSync(task.out, 'utf8'))
    if (!Array.isArray(evs)) throw Error('Missing JS test result for suite ' + task.idx)
    results[task.idx] = list(evs.map(([id, chunk]) => [BigInt(id), chunk]))
  }
  return list(results)
}

export function runJsSuites(sources, jobs) {
  return attempt(() => {
    const items = []
    while (sources.$tag === 'Cons') {
      const [src, next] = sources._0.$box
      items.push(src)
      sources = next
    }
    if (!items.length) return list([])
    const dir = mkdtempSync(resolve(tmpdir(), 'stag2-js-test-'))
    try {
      const tasks = items.map((src, i) => {
        const file = resolve(dir, `suite_${i}.mjs`)
        const out = resolve(dir, `out_${i}.json`)
        writeFileSync(file, bytes(src))
        return { idx: i, file, out, size: src.length }
      })
      tasks.sort((a, b) => b.size - a.size)
      const worker = resolve(dir, 'worker.mjs')
      writeFileSync(worker, [
        "import { writeFileSync } from 'node:fs'",
        "import { pathToFileURL } from 'node:url'",
        "process.on('message', async task => {",
        "  if (task === null) { process.exit(0) }",
        "  try {",
        "    const mod = await import(pathToFileURL(task.file).href)",
        "    writeFileSync(task.out, JSON.stringify(mod.default()), 'utf8')",
        "    process.send({ done: task.idx })",
        "  } catch (err) {",
        "    process.stderr.write((err instanceof Error ? (err.stack || err.message) : String(err)) + '\\n')",
        "    process.exit(1)",
        "  }",
        "})",
        "process.send({ ready: true })",
        ""
      ].join('\n'))
      return runWorkerPool(dir, worker, [], tasks, jobs)
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
}

export function runJsBundle(source, suiteCount, jobs) {
  return attempt(() => {
    const total = Number(suiteCount)
    if (!Number.isFinite(total) || total <= 0) return list([])
    const dir = mkdtempSync(resolve(tmpdir(), 'stag2-js-bundle-'))
    try {
      const bundle = resolve(dir, 'bundle.mjs')
      writeFileSync(bundle, bytes(source))
      const tasks = Array.from({ length: total }, (_, i) => ({
        idx: i,
        out: resolve(dir, `out_${i}.json`)
      }))
      const worker = resolve(dir, 'worker.mjs')
      writeFileSync(worker, [
        "import { writeFileSync } from 'node:fs'",
        "import { pathToFileURL } from 'node:url'",
        "const [bundlePath] = process.argv.slice(2)",
        "const { default: run } = await import(pathToFileURL(bundlePath).href)",
        "process.on('message', task => {",
        "  if (task === null) { process.exit(0) }",
        "  try {",
        "    writeFileSync(task.out, JSON.stringify(run(task.idx)), 'utf8')",
        "    process.send({ done: task.idx })",
        "  } catch (err) {",
        "    process.stderr.write((err instanceof Error ? (err.stack || err.message) : String(err)) + '\\n')",
        "    process.exit(1)",
        "  }",
        "})",
        "process.send({ ready: true })",
        ""
      ].join('\n'))
      return runWorkerPool(dir, worker, [bundle], tasks, jobs)
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
}
