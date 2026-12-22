import { spawnSync } from 'node:child_process'
import { isAbsolute, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { tmpdir } from 'node:os'
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs'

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

export function runNativeJit(ir, args, timeoutMs) {
  return attempt(() => {
    // The guest owns stdin, including any unread bytes after a line.
    const dir = mkdtempSync(join(tmpdir(), 'stag-jit-'))
    try {
      const file = join(dir, 'program.ll')
      writeFileSync(file, ir, 'latin1')
      const command = ['--exec', file]
      for (let i = 0; i < args.$len; ++i)
        command.push(Buffer.from(args.$buf[i], 'latin1').toString('utf8'))
      return invoke(process.env.STAG2_JIT || 'stag-jit', command, undefined, Number(timeoutMs))
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
}

export function linkNative(path, ir) {
  // Leave .. for the filesystem to traverse, including through symlinks.
  const file = Buffer.from(path, 'latin1').toString('utf8')
  const output = isAbsolute(file) ? file : './' + file
  const host = fileURLToPath(new URL('../../backends/native/jit/host.c', import.meta.url))
  return attempt(() => invoke(process.env.STAG2_CLANG || 'clang',
    ['-Wno-unused-command-line-argument', '-Wno-override-module', '-x', 'ir', '-', '-x', 'c', host, '-pthread', '-o', output], ir))
}
