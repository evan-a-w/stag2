import { writeFileSync, writeSync } from 'node:fs'
import { pathToFileURL } from 'node:url'

const [bundlePath] = process.argv.slice(2)

function die(err) {
  const msg = err instanceof Error ? (err.stack || err.message) : String(err)
  try { writeSync(2, msg + '\n') } catch {}
  process.exit(1)
}

function send(msg) {
  if (!process.connected || typeof process.send !== 'function') process.exit(1)
  process.send(msg, err => {
    if (err) process.exit(1)
  })
}

let run
try {
  const mod = await import(pathToFileURL(bundlePath).href)
  run = mod.default
} catch (err) {
  die(err)
}

process.on('message', task => {
  if (task === null) process.exit(0)
  try {
    const result = JSON.stringify(run(task.idx))
    if (Buffer.byteLength(result) > 64 * 1024 * 1024) die('JS test output exceeds 64 MiB')
    writeFileSync(task.out, result, 'utf8')
    send({ done: task.idx })
  } catch (err) {
    die(err)
  }
})

send({ ready: true })
