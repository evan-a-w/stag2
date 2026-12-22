import { strict as assert } from 'node:assert'
import { spawnSync } from 'node:child_process'
import { closeSync, copyFileSync, mkdirSync, mkdtempSync, openSync, readFileSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { dirname, join, resolve } from 'node:path'

const [worker, driver] = process.argv.slice(2)
if (!worker || !driver || !process.env.STAG_ROOT)
  throw new Error('Usage: STAG_ROOT=... node backends/native/jit/corpus.mjs WORKER MEASURE')
const root = resolve(process.env.STAG_ROOT)
const measure = resolve(driver)
const lib = resolve(dirname(measure), '../lib/jit/runner/stag_jit_runner.so')
const dir = mkdtempSync(join(tmpdir(), 'stag-corpus-'))
const run = (cwd, command, args, stdout = 'pipe') => {
  const result = spawnSync(command, args, {
    cwd, timeout: 120000, stdio: ['ignore', stdout, 'pipe']
  })
  if (result.error) throw result.error
  assert.equal(result.status, 0, cwd + '\n' + result.stderr)
  if (stdout === 'pipe') assert.equal(result.stderr.length, 0, String(result.stderr))
  return result
}

try {
  const pins = Object.fromEntries(readFileSync(new URL('../../../bootstrap/pins', import.meta.url), 'utf8')
    .trim().split('\n').filter(line => line && !line.startsWith('#')).map(line => line.split('=')))
  const git = (...args) => run(root, 'git', args).stdout.toString()
  assert.equal(git('rev-parse', 'HEAD').trim(), pins.stag, 'Expected pinned Stag 1')
  git('diff', '--quiet', 'HEAD', '--')
  const groups = { jit: [], exe: [] }
  for (const folder of ['tests', 'bench/programs']) {
    const tracked = new Set(git('ls-tree', '--name-only', '-z', pins.stag + ':' + folder).split('\0'))
    const files = [...tracked].filter(f => f.endsWith('.stag')).sort()
    assert.ok(files.length, folder)
    for (const file of files) {
      const name = join(folder, file)
      const cwd = join(dir, name)
      mkdirSync(cwd, { recursive: true })
      const sources = [file]
      const intf = file + 'i'
      if (tracked.has(intf)) sources.push(intf)
      const populate = where => {
        for (const f of sources) copyFileSync(join(root, folder, f), join(where, f))
      }
      populate(cwd)
      const report = run(cwd, measure, ['corpus', file, lib, ...sources.slice(1)]).stdout.toString()
      const match = /^(\d+)\n(jit|exe)\n$/.exec(report)
      assert.ok(match, name + ': ' + report)
      groups[match[2]].push({
        name, cwd, populate, count: Number(match[1]), expected: readFileSync(join(cwd, 'expected'))
      })
    }
  }
  const count = cases => cases.reduce((n, c) => n + c.count, 0)
  assert.ok(count(groups.jit) > count(groups.exe), 'Expected a majority of tests on ORC')
  console.log('Standalone files', groups.exe.map(c => c.name).join(', '))
  for (const runtime of ['c_runtime/libstag_rt.a', 'stag_runtime/libstag_rt_stag.a']) {
    const archive = join(root, '_build/default', runtime)
    const output = join(dir, 'stdout')
    const fd = openSync(output, 'w')
    let stats
    try {
      const modules = groups.jit.map(c => join(c.cwd, 'program.ll'))
      stats = run(dir, resolve(worker), ['--offsets', archive, ...modules], fd)
        .stderr.toString().trimEnd().split('\n')
    } finally {
      closeSync(fd)
    }
    assert.equal(stats.length, groups.jit.length, stats.join('\n'))
    const bytes = readFileSync(output)
    let start = 0
    groups.jit.forEach(({ name, expected }, index) => {
      const m = /^case (\d+) compile_us \d+ run_us \d+ status 0 stdout_end (\d+)$/.exec(stats[index])
      assert.ok(m && Number(m[1]) === index, name + ': ' + stats[index])
      const end = Number(m[2])
      assert.equal(end - start, expected.length, name)
      assert.deepEqual(bytes.subarray(start, end), expected, name)
      start = end
    })
    assert.equal(start, bytes.length)
    for (const { cwd, name, expected, populate } of groups.exe) {
      run(cwd, measure, ['link', archive])
      const isolated = mkdtempSync(join(dir, 'guest-'))
      populate(isolated)
      assert.deepEqual(run(isolated, join(cwd, 'guest'), []).stdout, expected, name)
    }
    for (const [mode, cases] of Object.entries(groups))
      console.log(runtime, mode, cases.length, 'files,', count(cases), 'expect tests matched Treewalk output')
  }
} finally {
  rmSync(dir, { recursive: true, force: true })
}
