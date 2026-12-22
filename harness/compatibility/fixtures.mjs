import { execFileSync } from 'node:child_process'
import { readFileSync } from 'node:fs'

export function sharedFixtures(root) {
  const pins = Object.fromEntries(readFileSync(new URL('../../bootstrap/pins', import.meta.url), 'utf8')
    .trim().split('\n').filter(line => line && !line.startsWith('#')).map(line => line.split('=')))
  function git(...args) {
    return execFileSync('git', args, { cwd: root, timeout: 10000 })
  }
  if (git('rev-parse', 'HEAD').toString().trim() !== pins.stag) throw Error('Expected pinned Stag 1')
  const tracked = git('ls-tree', '-z', '--name-only', pins.stag + ':tests').toString()
    .split('\0').filter(name => /\.stagi?$/.test(name)).map(name => 'tests/' + name)
  if (!tracked.some(file => file.endsWith('.stag'))) throw Error('No shared fixtures')
  return { tracked, stag: pins.stag, read: file => git('show', pins.stag + ':' + file) }
}
