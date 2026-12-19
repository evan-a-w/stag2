import {execFileSync} from 'node:child_process'
import {join} from 'node:path'

const [root, corpus] = process.argv.slice(2)
if (!root || !corpus) throw new Error("Usage: node compare.mjs STAG_ROOT syntax_corpus.mjs")
const stag = join(root, '_build/default/bin/stag/main.exe')
const run = (program, ...args) => execFileSync(program, args, {
  timeout: 60000, maxBuffer: 32 << 20, encoding: 'utf8'
})
const sources = (dir, ...patterns) => run('git', '-C', dir, 'ls-files', '-z', '--', ...patterns)
  .split('\0').filter(Boolean).map(file => join(dir, file))
const files = [...sources(root, 'tests/*.stag', 'tests/*.stagi', 'stdlib/*.stag', 'stdlib/*.stagi'),
  ...sources('.', '*.stag', '*.stagi')]
let failures = 0
let tokens = 0
for (let i = 0; i < files.length; i += 16) {
  const batch = files.slice(i, i + 16)
  const output = run(process.execPath, corpus, '--tokens', ...batch).split(/^file\t/m).slice(1)
  if (output.length !== batch.length) throw new Error('missing file results')
  for (const [j, path] of batch.entries()) {
    const report = output[j]
    const prefix = path + '\n'
    if (!report.startsWith(prefix)) throw new Error('file order changed')
    const actual = report.slice(prefix.length)
    const expected = run(stag, 'dump-tokens', path)
    tokens += expected.split('\n').length - 1
    if (expected === actual) continue
    const a = actual.split('\n')
    const b = expected.split('\n')
    const k = Array.from({length: Math.max(a.length,b.length)}).findIndex((_, n) => a[n] !== b[n])
    if (++failures <= 10) console.error(path, k, 'expected', b[k], 'got', a[k])
  }
}
console.log({files: files.length, tokens, failures})
if (failures) process.exitCode = 1
