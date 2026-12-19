// Until the Stag 2 native emitter is available, use the pinned compiler as
// the producer of verified modules. IR generation is outside both timings.
import { mkdtempSync, readdirSync, copyFileSync, renameSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { spawnSync } from 'node:child_process'
import { strict as assert } from 'node:assert'

const [worker, driver, option, ...extra] = process.argv.slice(2)
if (!process.env.STAG_ROOT || !worker || !driver || extra.length || (option && option !== '--aot')) {
  throw new Error('Usage: STAG_ROOT=... node native/jit/test.mjs WORKER MEASURE [--aot]')
}
const full = option === '--aot'
const measure = resolve(driver)
const ready = Buffer.from('ready\n')
const root = resolve(process.env.STAG_ROOT)
const build = join(root, '_build/default')
const host = resolve(worker)
const directory = mkdtempSync(join(tmpdir(), 'stag-llvm-'))
const run = (cmd, args, status = 0) => {
  const r = spawnSync(cmd, args, { cwd: directory, timeout: 30000 })
  if (r.error) throw r.error
  assert.equal(r.status, status, cmd + ' ' + args.join(' ') + '\n' + r.stderr)
  return r
}

try {
  const lib = resolve(driver, '../../lib/jit/runner/stag_jit_runner.so')
  writeFileSync(join(directory, 'main.stag'), 'let%expect_test "bad" = print_int 42; [%expect "0"]')
  assert.match(run(measure, ['corpus', 'main.stag', lib], 2).stderr.toString(), /actual 42/)
  writeFileSync(join(directory, 'main.stag'), 'let a = 42')
  writeFileSync(join(directory, 'main.stagi'), 'val a : bool')
  assert.match(run(measure, ['corpus', 'main.stag', lib, 'main.stagi'], 1).stderr.toString(), /Signature_value_mismatch/)
  rmSync(join(directory, 'main.stagi'))
  const fixtures = readdirSync('js_test').filter(p => p.endsWith('.stag.in')).sort()
  assert.ok(fixtures.length > 0)
  const programs = fixtures.map(file => {
    copyFileSync(join('js_test', file), join(directory, 'main.stag'))
    const ll = file + '.ll'
    run(measure, ['ir', 'main.stag'])
    renameSync(join(directory, 'program.ll'), join(directory, ll))
    const output = run(measure, ['runtime', 'main.stag']).stdout
    assert.deepEqual(output.subarray(0, ready.length), ready, file + ': missing runtime ready marker')
    const expected = output.subarray(ready.length)
    if (full) {
      run(join(build, 'bin/stag/main.exe'), ['compile', '-O', '0', '-o', 'ref', 'main.stag'])
      assert.deepEqual(run('./ref', []).stdout, expected, file)
    }
    return { ll, expected }
  })
  for (const runtime of ['c_runtime/libstag_rt.a', 'stag_runtime/libstag_rt_stag.a']) {
    const archive = join(build, runtime)
    const batch = [...programs, ...[...programs].reverse()]
    const expected = Buffer.concat(batch.map(p => p.expected))
    const start = performance.now()
    const result = run(host, [archive, ...batch.map(p => p.ll)])
    const jit = performance.now() - start
    assert.deepEqual(result.stdout, expected)
    const stats = result.stderr.toString().trim().split('\n')
    assert.equal(stats.length, batch.length)
    stats.forEach((s, i) => assert.match(s, new RegExp('^case ' + i + ' compile_us [0-9]+ run_us [0-9]+ status 0$')))
    const summary = [runtime, batch.length, 'cases, ORC', jit.toFixed(1), 'ms']
    if (full) {
      const before = performance.now()
      for (const { ll, expected } of batch) {
        run('clang', ['-O0', '-Wno-override-module', ll, archive, '-lm', '-o', 'test'])
        assert.deepEqual(run('./test', []).stdout, expected, ll)
      }
      summary.push('clang + run', (performance.now() - before).toFixed(1), 'ms')
    }
    console.log(...summary)
    writeFileSync(join(directory, 'bad.ll'), 'declare void @stag_test_init()\ndefine i32 @main(i32 %n, ptr %p) { call void @stag_test_init() ret i32 0 }')
    assert.match(run(host, [archive, 'bad.ll'], 1).stderr.toString(), /isolated executable/)
    writeFileSync(join(directory, 'bad.ll'), 'define void @main() { ret void }')
    assert.match(run(host, [archive, 'bad.ll'], 1).stderr.toString(), /expected a definition/)
    writeFileSync(join(directory, 'bad.ll'), 'define i32 @main(i32 %n, ptr %p) { ret i32 7 }')
    assert.match(run(host, [archive, 'bad.ll'], 7).stderr.toString(), /status 7/)
  }
} finally {
  rmSync(directory, { recursive: true, force: true })
}
