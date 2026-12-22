// Baseline adapter. Ask the pinned OCaml test runners for registered tests.
import { execFileSync } from 'node:child_process'
import { readFileSync } from 'node:fs'
import { fileURLToPath } from 'node:url'
import { dirname, join, resolve } from 'node:path'

const root = resolve(process.env.STAG_ROOT ?? process.argv[2] ?? '.')
const pins = Object.fromEntries(readFileSync(new URL('../../bootstrap/pins', import.meta.url), 'utf8')
  .trim().split('\n').filter(line => line && !line.startsWith('#')).map(line => line.split('=')))
function run(cmd, args, cwd = root, timeout = 60000) {
  return execFileSync(cmd, args, { cwd, timeout, encoding: 'utf8', maxBuffer: 32 << 20 })
}
function files(...args) {
  return run('git', ['ls-tree', '-r', '--name-only', '-z', pins.stag, '--', ...args])
    .split('\0').filter(Boolean)
}
if (run('git', ['rev-parse', 'HEAD']).trim() !== pins.stag) throw Error('Expected pinned Stag 1')
run('git', ['diff', '--quiet', 'HEAD', '--'])
if (run('git', ['ls-files', '--others', '--exclude-standard', '-z'])) {
  throw Error('Untracked files in the Stag 1 checkout could alter test discovery')
}
const tracked = new Set(files())
const runners = []
const excluded = []
for (const path of tracked) {
  if (!path.endsWith('/dune')) continue
  const dune = readFileSync(join(root, path), 'utf8')
  if (!dune.includes('(inline_tests')) continue
  const names = [...dune.matchAll(/^\s*\(name\s+([a-z_0-9]+)\)/gm)]
  if (names.length !== 1) throw Error('Review runner discovery for ' + path)
  const name = names[0][1], dir = dirname(path)
  if (dir === 'lib/driver/test/linux' && process.platform !== 'linux') {
    excluded.push({ dir, reason: 'Linux only' })
    continue
  }
  runners.push({ dir, name, target: join(dir, '.' + name + '.inline-tests/inline-test-runner.exe') })
}
if (!runners.length) throw Error('No inline test runners discovered')
run('nix', ['develop', '-c', 'dune', 'build', '-j', process.env.JOBS ?? '4',
  ...runners.map(r => r.target)], root, 1200000)
const seen = new Set()
const cases = []
for (const { dir, name, target } of runners) {
  const exe = join(root, '_build/default', target)
  const output = run(exe, ['inline-test-runner', name, '-list-test-names', '-no-color'], join(root, dir))
  for (const line of output.trimEnd().split('\n')) {
    const match = /^File "([^"]+)", line (\d+), characters (\d+)-(\d+): (.*) \([\d.]+ sec\)$/.exec(line)
    if (!match) throw Error('Unexpected runner output for ' + name + ': ' + line)
    const [, file, row, from, to, description] = match
    const path = tracked.has(file) ? file : join(dir, file)
    if (!tracked.has(path)) throw Error('Unknown source ' + path)
    const id = path + ':' + row + ':' + from + '-' + to
    if (seen.has(id)) throw Error('Ambiguous test origin ' + id)
    seen.add(id)
    cases.push({ id, runner: name, description })
  }
}
const cram = [...tracked].filter(file => file.endsWith('.t'))
const fixtures = []
for (const file of tracked) {
  if (!/\.stagi?$/.test(file)) continue
  if (file.startsWith('editors/vscode/')) excluded.push({ file, reason: 'VS Code' })
  else if (!file.startsWith('stdlib/') && !file.startsWith('stag_runtime/')) fixtures.push(file)
}
const compilerRoot = fileURLToPath(new URL('../../', import.meta.url))
const sinkRoot = resolve(process.env.SINK_ROOT ?? join(compilerRoot, 'sink'))
pins.sink = run('git', ['rev-parse', ':sink'], compilerRoot).trim()
const sink = run('git', ['ls-tree', '-r', '--name-only', '-z', pins.sink, '--', 'test'],
  sinkRoot).split('\0').filter(file => /\.stagi?$/.test(file))
// Stag 1 has no test listing command. Keep lexical declarations separate
// from registered runner cases, since expansion can affect registration.
function declarations(dir, paths) {
  const result = []
  for (const file of paths.filter(path => path.endsWith('.stag'))) {
    const src = readFileSync(join(dir, file))
    const text = run(join(root, '_build/default/bin/stag/main.exe'), ['dump-tokens', file], dir)
    const tokens = text.trimEnd().split('\n').filter(Boolean).map(line => {
      const match = /^\((\S+) (\d+) (\d+)\)$/.exec(line)
      if (!match) throw Error('Unexpected token in ' + file + ': ' + line)
      const [, kind, start, end] = match
      return { kind, start: Number(start), end: Number(end) }
    })
    const raw = t => src.toString('utf8', t.start, t.end)
    for (const [i, token] of tokens.entries()) {
      if (token.kind !== 'expect' || raw(token) !== 'let%expect_test') continue
      const next = tokens[i+1]
      const name = next && ['string', 'quoted_string'].includes(next.kind) ? raw(next) : null
      result.push({ file, offset: token.start, name })
    }
  }
  return result
}
if (run('git', ['rev-parse', 'HEAD'], sinkRoot).trim() !== pins.sink) throw Error('Expected pinned Sink')
run('git', ['diff', '--quiet', 'HEAD', '--', 'test'], sinkRoot)
const expect = { stag: declarations(root, fixtures), sink: declarations(sinkRoot, sink) }
console.error({ runners: runners.length, inline: cases.length, cram: cram.length,
  fixtures: fixtures.length, sink: sink.length, stagExpect: expect.stag.length, sinkExpect: expect.sink.length, excluded: excluded.length })
console.log(JSON.stringify({ pins, cases, cram, fixtures, sink, expect, excluded }, null, 2))
