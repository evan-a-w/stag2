import { chmodSync, lstatSync, mkdirSync, mkdtempSync, readdirSync,
  realpathSync, renameSync, rmSync, statSync, writeFileSync } from 'node:fs'
import { createHash } from 'node:crypto'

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

export function digest(contents) {
  return createHash('sha256').update(bytes(contents)).digest('hex')
}

export function ensureDirectory(path) {
  return attempt(() => {
    const name = bytes(path)
    try {
      mkdirSync(name)
    } catch (error) {
      if (error.code !== 'EEXIST' || !lstatSync(name).isDirectory()) throw error
    }
  })
}

export function removeFile(path) {
  return attempt(() => rmSync(bytes(path), { force: true }))
}

export function atomicWrite(path, contents) {
  return attempt(() => {
    const target = bytes(path)
    const info = lstatSync(target, { throwIfNoEntry: false })
    if (info && !info.isFile()) throw Error('Expected a regular file')
    const prefix = path.slice(0, path.lastIndexOf('/') + 1) + '.stag-'
    const dir = mkdtempSync(bytes(prefix), { encoding: 'buffer' })
    try {
      const temp = Buffer.concat([dir, Buffer.from('/new')])
      writeFileSync(temp, bytes(contents), { flag: 'wx' })
      if (info) chmodSync(temp, info.mode & 0o777)
      renameSync(temp, target)
    } finally {
      rmSync(dir, { recursive: true, force: true })
    }
  })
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

export function monotonicNs() {
  return process.hrtime.bigint()
}
