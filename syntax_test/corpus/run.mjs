// Run from the repository root with the path to the compiled syntax_corpus executable.
import { readdirSync } from 'node:fs'
import { spawnSync } from 'node:child_process'
import { join } from 'node:path'

function sources(directory) {
  return readdirSync(directory, { withFileTypes: true }).flatMap(entry => {
    const path = join(directory, entry.name)
    if (entry.isDirectory() && !/^[._]/.test(entry.name)) return sources(path)
    return entry.isFile() && /\.stagi?$/.test(entry.name) ? [path] : []
  })
}

const [compiler] = process.argv.slice(2)
if (!compiler) throw new Error('Expected path to syntax_corpus.mjs')
const paths = sources('.').sort()
const files = []
const items = {}
const diagnostics = {}
for (let i = 0; i < paths.length; i += 32) {
  const batch = paths.slice(i, i + 32)
  const run = spawnSync(process.execPath, [compiler, ...batch], { encoding: 'utf8', timeout: 60000 })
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
const clean = files.filter(file => !file.diagnostics.length).length
console.log(JSON.stringify({ total: paths.length, clean, items, diagnostics, files }, null, 2))
