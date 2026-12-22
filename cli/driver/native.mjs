import { spawnSync } from 'node:child_process'
import { resolve } from 'node:path'

// Pass IR on stdin, keeping the output path separate from compiler options.
function invoke(command, args, ir) {
  try {
    const job = spawnSync(command, args, {
      input: Buffer.from(ir, 'latin1'), stdio: ['pipe', 'inherit', 'inherit']
    })
    if (job.error) throw job.error
    if (job.signal) throw Error(command + ' terminated by ' + job.signal)
    return { $tag: 'Ok', _0: BigInt(job.status) }
  } catch (error) {
    return { $tag: 'Error', _0: Buffer.from(error.message).toString('latin1') }
  }
}

export function runNativeJit(ir) {
  return invoke(process.env.STAG2_JIT || 'stag-jit', ['--quiet', '--no-runtime', '-'], ir)
}

export function linkNative(path, ir) {
  const output = resolve(Buffer.from(path, 'latin1').toString('utf8'))
  return invoke(process.env.STAG2_CLANG || 'clang',
    ['-Wno-unused-command-line-argument', '-Wno-override-module', '-x', 'ir', '-', '-o', output], ir)
}
