import { spawnSync } from 'node:child_process'
import { isAbsolute } from 'node:path'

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
  // Leave .. for the filesystem to traverse, including through symlinks.
  const file = Buffer.from(path, 'latin1').toString('utf8')
  const output = isAbsolute(file) ? file : './' + file
  return invoke(process.env.STAG2_CLANG || 'clang',
    ['-Wno-unused-command-line-argument', '-Wno-override-module', '-x', 'ir', '-', '-o', output], ir)
}
