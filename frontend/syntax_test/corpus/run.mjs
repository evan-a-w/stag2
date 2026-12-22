// Run from the repository root with the path to the compiled syntax_corpus executable.
import { existsSync, readdirSync } from 'node:fs'
import { execFileSync, spawnSync } from 'node:child_process'
import { join, resolve } from 'node:path'
import { sharedFixtures } from '../../../harness/compatibility/fixtures.mjs'

// In an archive there is no index. Use the project's source directories
// and stop at nested projects, including temporary build fixtures.
function archiveSources(directory) {
  if (directory !== '.' && existsSync(join(directory, 'stag-project'))) return []
  const sourceDir = existsSync(join(directory, 'stag'))
  return readdirSync(directory, { withFileTypes: true }).flatMap(entry => {
    const path = join(directory, entry.name)
    if (entry.isDirectory() && !/^[._]/.test(entry.name)) return archiveSources(path)
    return sourceDir && entry.isFile() && /\.stagi?$/.test(entry.name) ? [path] : []
  })
}

const [compiler, option] = process.argv.slice(2)
if (option && option !== '--shared') throw Error('Expected --shared')
if (option && !process.env.STAG_ROOT) throw Error('Set STAG_ROOT to the pinned checkout')
const cwd = option ? resolve(process.env.STAG_ROOT) : process.cwd()
function sharedSources() {
  const { tracked, stag } = sharedFixtures(cwd)
  execFileSync('git', ['diff', '--quiet', stag, '--', 'tests'], { cwd, timeout: 10000 })
  return tracked
}
if (!compiler) throw new Error('Expected path to syntax_corpus.mjs')
const paths = option ? sharedSources() : (existsSync('.git')
  ? execFileSync('git', ['ls-files', '-z', '--', '*.stag', '*.stagi'], { encoding: 'utf8' })
      .split('\0').filter(Boolean)
  : archiveSources('.')).sort()
const files = []
const items = {}
const diagnostics = {}
for (let i = 0; i < paths.length; i += 32) {
  const batch = paths.slice(i, i + 32)
  const run = spawnSync(process.execPath, [resolve(compiler), ...batch], { cwd, encoding: 'utf8', timeout: 60000 })
  if (run.error) throw run.error
  if (run.status !== 0) throw new Error(run.stderr)
  let current
  for (const line of run.stdout.trimEnd().split('\n')) {
    const [kind, key, from, to, token, message] = line.split('\t')
    if (kind === 'file') {
      if (key !== paths[files.length]) throw new Error('Unexpected report for ' + key)
      current = { path: key, items: {}, diagnostics: [] }
      files.push(current)
    } else if (kind === 'item') {
      current.items[key] = (current.items[key] ?? 0) + 1
      items[key] = (items[key] ?? 0) + 1
    } else if (kind === 'error') {
      current.diagnostics.push({ code: key, from: Number(from), to: Number(to), token, message })
      diagnostics[key] = (diagnostics[key] ?? 0) + 1
    } else throw new Error('Malformed corpus report')
  }
}
if (!paths.length || files.length !== paths.length) throw new Error('Incomplete corpus')
const failed = files.filter(file => file.diagnostics.length || file.items.recovery)
const clean = files.length - failed.length
for (const file of failed) {
  for (const { from, to, message } of file.diagnostics) {
    console.error(`${file.path} [${from},${to}): ${message}`)
  }
  if (!file.diagnostics.length) console.error(`${file.path}: unexpected recovery node`)
}
if (failed.length) process.exitCode = 1
console.log(JSON.stringify({ total: paths.length, clean, items, diagnostics, files }, null, 2))
