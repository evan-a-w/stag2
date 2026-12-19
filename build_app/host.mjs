import { lstatSync, readdirSync, realpathSync, statSync } from 'node:fs'

const bytes = path => Buffer.from(path, 'latin1')
const text = path => path.toString('latin1')

function attempt(action) {
  try {
    return { $tag: 'Ok', _0: action() }
  } catch (error) {
    return { $tag: 'Error', _0: Buffer.from(error.code ?? error.message, 'utf8').toString('latin1') }
  }
}

export function directoryNames(path) {
  return attempt(() => {
    const entries = readdirSync(bytes(path), { encoding: 'buffer' })
    return entries.reduceRight((tail, name) => ({
      $tag: 'Cons', _0: { $box: [text(name), tail] }
    }), { $tag: 'Nil' })
  })
}

export function canonicalDirectory() {
  return attempt(() => text(realpathSync.native('.', { encoding: 'buffer' })))
}

export function pathKind(path) {
  return attempt(() => {
    const name = bytes(path)
    const info = lstatSync(name, { throwIfNoEntry: false })
    if (info?.isDirectory()) return { $tag: 'Directory' }
    if (info?.isFile() || (info?.isSymbolicLink() && statSync(name).isFile())) {
      return { $tag: 'File' }
    }
    return { $tag: 'Other' }
  })
}
