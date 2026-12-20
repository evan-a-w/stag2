import { fileURLToPath } from 'node:url'
import { spawnSync } from 'node:child_process'
import { createHash } from 'node:crypto'
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { basename, join, resolve } from 'node:path'
import { sharedFixtures } from './fixtures.mjs'
import { disposition } from './result.mjs'

const [inventoryFile, driver, ...requested] = process.argv.slice(2)
const jit = requested[0] === '--jit'
if (jit) requested.shift()
if (!driver || !process.env.STAG_ROOT) throw Error('Set STAG_ROOT and pass inventory.json stag2_build.mjs')
const root = resolve(process.env.STAG_ROOT)
const reference = join(root, '_build/default/bin/stag/main.exe')
const candidate = resolve(driver)
// Runs the JS-hosted compiler with a deep stack.
const launcher = fileURLToPath(new URL('../../bootstrap/node', import.meta.url))
const inventory = JSON.parse(readFileSync(inventoryFile))
const { tracked, stag, read } = sharedFixtures(root)
if (inventory.pins.stag !== stag) throw Error('Expected pinned inventory')
const paths = tracked.filter(path => path.endsWith('.stag'))
if (!paths.length || tracked.some(file => !inventory.fixtures.includes(file)))
  throw Error('Incomplete fixture inventory')
for (const file of requested) {
  if (!paths.includes(file)) throw Error('Unknown fixture ' + file)
}
const selected = requested.length ? paths.filter(path => requested.includes(path)) : paths

const fuel = '100000000'
const timeout = Number(process.env.STAG_COMPARE_TIMEOUT_MS ?? 300000)
if (!Number.isSafeInteger(timeout) || timeout <= 0 || timeout > 2147483647)
  throw Error('STAG_COMPARE_TIMEOUT_MS must be a positive 32-bit integer')
function run(exe, args, inputs, correction) {
  const cwd = mkdtempSync(join(tmpdir(), 'stag-expect-'))
  try {
    for (const [file, bytes] of inputs) writeFileSync(join(cwd, basename(file)), bytes)
    writeFileSync(join(cwd, 'stag-project'), '')
    writeFileSync(join(cwd, 'stag'), '(test (name fixture))\n')
    const { status, signal, error, stdout, stderr } = spawnSync(exe, args, {
      cwd, timeout, killSignal: 'SIGKILL', maxBuffer: 16 << 20
    })
    const path = join(cwd, correction)
    return { args, status, signal, error: error?.code, stdout: stdout?.toString('base64'),
      stderr: stderr?.toString('base64'), diagnostics: stderr?.toString(),
      correction: existsSync(path) ? readFileSync(path).toString('base64') : null }
  } finally {
    rmSync(cwd, { recursive: true, force: true })
  }
}

function compare(file) {
  const name = basename(file)
  const sources = [file]
  if (tracked.includes(file + 'i')) sources.push(file + 'i')
  const inputs = sources.map(path => [path, read(path)])
  const declarations = inventory.expect.stag.filter(d => d.file === file)
  const stag1 = run(reference, ['test', '-fuel', fuel, '-time-limit', 'none',
    '-max-depth', '100000', name], inputs, name + '.corrected')
  const stag2 = run(launcher, [candidate, 'test', ...(jit ? ['--jit'] : ['-fuel', fuel]), 'fixture'],
    inputs, '_stag/' + name + '.corrected')
  const result = disposition(stag1, stag2)
  console.error(file, declarations.length, result, (stag1.diagnostics || stag2.diagnostics || '').split('\n')[0])
  return { file, sources, declarations, result, stag1, stag2 }
}

const digest = file => createHash('sha256').update(readFileSync(file)).digest('hex')
const host = { platform: process.platform, arch: process.arch, node: process.version }
const binaries = { stag1: digest(reference), stag2: digest(candidate) }
const files = selected.map(compare)
const summary = Object.entries(Object.groupBy(files, f => f.result)).map(([result, group]) => ({
  result, files: group.length, declarations: group.reduce((n, f) => n + f.declarations.length, 0)
}))
console.error(summary)
console.log(JSON.stringify({ stag, host, binaries, target: jit ? 'jit' : 'interpreter', fullCorpus: !requested.length, timeout, summary, files }, null, 2))
if (files.some(f => f.result !== 'file-passed')) process.exitCode = 1
