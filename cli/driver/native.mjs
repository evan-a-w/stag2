import { spawnSync } from 'node:child_process'
import { basename, delimiter, dirname, isAbsolute, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { tmpdir } from 'node:os'
import { createHash } from 'node:crypto'
import { readFileSync, existsSync, mkdirSync, renameSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs'

function attempt(run) {
  try {
    return run()
  } catch (error) {
    return { $tag: 'Error', _0: Buffer.from(error.message).toString('latin1') }
  }
}

function invoke(command, args, ir, timeout = 0) {
  const job = spawnSync(command, args, ir === undefined ? { stdio: 'inherit', timeout } : {
    input: Buffer.from(ir, 'latin1'), stdio: ['pipe', 'inherit', 'inherit']
  })
  if (job.error) throw job.error
  if (job.signal) throw Error(command + ' terminated by ' + job.signal)
  return { $tag: 'Ok', _0: BigInt(job.status) }
}

const clang = process.env.STAG2_CLANG || 'clang'
const include = fileURLToPath(new URL('../../backends/native/include/', import.meta.url))
const cFlags = ['-pthread', '-I', include]
const utf8 = value => Buffer.from(value, 'latin1').toString('utf8')
const strings = array => array.$buf.slice(0, array.$len).map(utf8)

const libraryDirs = (process.env.LIBRARY_PATH || '').split(delimiter).filter(Boolean).map(path => resolve(path))
const darwin = process.platform === 'darwin'
const quiet = '-Wno-unused-command-line-argument'
const rpath = path => ['-Xlinker', '-rpath', '-Xlinker', path]
const search = libraryDirs.flatMap(path => ['-L', path, ...rpath(path)])
const linkFlags = darwin ? search : [...search, '-Wl,--disable-new-dtags']

function nativeInputs(inputs) {
  if (!inputs) return {sources: [], libraries: []}
  return {
    cache: inputs.cache_dir.$tag === 'Some' ? resolve(utf8(inputs.cache_dir._0)) : undefined,
    sources: strings(inputs.c_sources).map(path => isAbsolute(path) ? path : './' + path),
    libraries: strings(inputs.c_libraries)
  }
}

function runClang(args, input) {
  const job = spawnSync(clang, args, {input, maxBuffer: 128 * 1024 * 1024})
  if (job.error) throw job.error
  if (job.status !== 0) throw Error(clang + ': ' + (job.signal || job.stderr.toString()))
  return job
}

function compile(args, input) {
  return runClang(args, input).stdout
}

function cacheKey(parts) {
  const hash = createHash('sha256')
  for (const part of parts) {
    hash.update(String(Buffer.byteLength(part))).update(':').update(part)
  }
  return hash.digest('hex')
}

// An unavailable cache is a performance issue only. Build on the same
// filesystem as the destination for atomic publication when possible.
function artefact(cache, dir, name, build) {
  let tmp
  if (cache) {
    const target = join(cache, name)
    try {
      if (existsSync(target)) return target
      mkdirSync(cache, {recursive: true})
      tmp = mkdtempSync(join(cache, 'compile-'))
    } catch {
      cache = undefined
    }
    if (tmp) {
      const file = join(tmp, name)
      try {
        build(file)
        try {
          renameSync(file, target)
          return target
        } catch {
          // Cache may have disappeared or become read-only.
        }
      } finally {
        rmSync(tmp, {recursive: true, force: true})
      }
    }
  }
  const file = join(dir, name)
  build(file)
  return file
}

const emptyUnit = 'typedef int stag_empty;\n'

function darwinInputs(data) {
  const files = []
  for (let i = 0; i < data.length;) {
    const opcode = data[i++]
    const end = data.indexOf(0, i)
    if (end < 0) throw Error('Truncated linker dependency record')
    if (opcode === 0x10) files.push(data.toString('utf8', i, end))
    i = end + 1
  }
  return files
}

function makeInputs(data) {
  // Only the first rule lists inputs. GNU ld emits one path per
  // continuation with literal spaces, while LLD escapes Make tokens.
  const rule = data.toString().split(/\r?\n/)
  const files = []
  for (const [index, line] of rule.entries()) {
    const inputs = index === 0 ? line.slice(line.indexOf(':') + 1) : line
    const part = inputs.replace(/\\$/, '').trim()
    if (part && existsSync(part)) {
      files.push(part)
    } else {
      for (const word of part.match(/(?:\\.|[^\s\\])+/g) || [])
        files.push(word.replace(/\\(.)/g, '$1').replaceAll('$$', '$'))
    }
    if (!line.endsWith('\\')) break
  }
  return files
}

// Let the same compiler driver and linker that build the executable
// select each library, including paths injected by the Nix toolchain.
function resolveLibraries(names, dir) {
  if (!names.length) return {resolved: [], runtimePaths: []}
  const args = [quiet, '-shared', '-x', 'c', '-', ...linkFlags]
  if (!darwin) args.push('-Wl,--no-as-needed')
  const depfile = join(dir, 'link.d')
  const option = darwin ? '-dependency_info' : '--dependency-file'
  runClang([...args, '-Xlinker', option, '-Xlinker', depfile,
    ...names.map(name => '-l' + name), '-o', '/dev/null'], emptyUnit)
  const data = readFileSync(depfile)
  const files = (darwin ? darwinInputs(data) : makeInputs(data)).map(path => resolve(path))
  const resolved = names.map(name => {
    const stem = 'lib' + name
    const candidates = new Set([stem + '.a', ...(darwin ?
      [stem + '.dylib', stem + '.tbd'] : [stem + '.so'])])
    const path = files.find(file => candidates.has(basename(file)))
    if (!path && !darwin) throw Error('Missing linker dependency for -l' + name)
    return {name, path}
  })
  const dirs = new Set(resolved.filter(lib => lib.path).map(lib => dirname(lib.path)))
  const runtimePaths = [...dirs].filter(path => !libraryDirs.includes(path)).flatMap(rpath)
  return {resolved, runtimePaths}
}

function libraryInputs(names, cache, dir, tool) {
  const {resolved, runtimePaths} = resolveLibraries(names, dir)
  const args = [quiet, '-shared', '-x', 'c', '-', ...linkFlags, ...runtimePaths]
  if (!darwin) args.push('-Wl,--no-as-needed')

  // Each contiguous run of shared inputs gets its own search handle.
  // Combining across an archive would change first-definition precedence.
  const flags = []
  let shared = []
  function flush() {
    if (!shared.length) return
    const options = [...args, ...shared.map(lib =>
      darwin ? '-Wl,-reexport-l' + lib.name : '-l' + lib.name)]
    const key = cacheKey([tool, JSON.stringify(options),
      ...shared.flatMap(lib => lib.path ? [lib.path, readFileSync(lib.path)] : [lib.name])])
    const library = artefact(cache, dir, key + (darwin ? '.dylib' : '.so'),
      output => compile([...options, '-o', output], emptyUnit))
    flags.push('--library', library)
    shared = []
  }
  for (const lib of resolved) {
    if (lib.path?.endsWith('.a')) {
      flush()
      flags.push('--archive', lib.path)
    } else shared.push(lib)
  }
  flush()
  return flags
}

export function jitInputs(inputs, dir) {
  const {cache, sources, libraries} = nativeInputs(inputs)
  if (!sources.length && !libraries.length) return []
  const env = Object.entries(process.env).filter(([key]) =>
    /^(NIX_|MACOSX_DEPLOYMENT_TARGET$|SDKROOT$|CLANG_|LIBRARY_PATH$)/.test(key)).sort()
  const tool = cacheKey([clang, compile(['--version']), JSON.stringify(env)])
  const flags = []
  const common = [quiet, '-pthread', '-fPIC']
  const options = [...common, '-x', 'cpp-output', '-c', '-emit-llvm', '-']
  for (const source of sources) {
    const unit = compile([...common, '-I', include, '-E', source])
    const key = cacheKey([tool, JSON.stringify(options), unit])
    const bitcode = artefact(cache, dir, key + '.bc',
      output => compile([...options, '-o', output], unit))
    flags.push('--bitcode', bitcode)
  }
  flags.push(...libraryInputs(libraries, cache, dir, tool))
  return flags
}

export function runNativeJit(ir, args, timeoutMs, inputs) {
  return attempt(() => {
    // The guest owns stdin, including any unread bytes after a line.
    const dir = mkdtempSync(join(tmpdir(), 'stag-jit-'))
    try {
      const file = join(dir, 'program.ll')
      writeFileSync(file, ir, 'latin1')
      const command = ['--exec', ...jitInputs(inputs, dir), file]
      for (let i = 0; i < args.$len; ++i)
        command.push(utf8(args.$buf[i]))
      return invoke(process.env.STAG2_JIT || 'stag-jit', command, undefined, Number(timeoutMs))
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
}

export function linkNative(path, ir, inputs) {
  // Leave .. for the filesystem to traverse, including through symlinks.
  const file = utf8(path)
  const output = isAbsolute(file) ? file : './' + file
  const host = fileURLToPath(new URL('../../backends/native/jit/host.c', import.meta.url))
  const {sources, libraries} = nativeInputs(inputs)
  return attempt(() => {
    const dir = libraries.length ? mkdtempSync(join(tmpdir(), 'stag-link-')) : undefined
    try {
      const {runtimePaths} = resolveLibraries(libraries, dir)
      return invoke(clang, [quiet, '-Wno-override-module', '-x', 'ir', '-', '-x', 'c', host,
        ...cFlags, ...sources, ...linkFlags, ...runtimePaths,
        ...libraries.map(name => '-l' + name), '-o', output], ir)
    } finally {
      if (dir) rmSync(dir, {recursive: true, force: true})
    }
  })
}
