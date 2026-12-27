import { spawn } from 'node:child_process'
import { readFileSync, writeSync } from 'node:fs'

const MAX_STDERR = 65536
const SHUTDOWN_TIMEOUT_MS = 5000

const [specPath] = process.argv.slice(2)
const {
  execPath,
  stackFlags,
  worker,
  bundle,
  tasks,
  workerCount,
  isolate,
  suiteTimeoutMs
} = JSON.parse(readFileSync(specPath, 'utf8'))

const children = new Set()
let failed = false
let nextTask = 0

function killChild(child) {
  try { child.kill('SIGKILL') } catch {}
}

function killAll() {
  for (const child of children) killChild(child)
}

function fail(message, exitCode = 1) {
  if (failed) return
  failed = true
  try { writeSync(2, message + '\n') } catch {}
  // The async host made this coordinator the group leader. Signal the
  // group before exiting, while the id still belongs to us. This also
  // reaches subprocesses created by a guest inside a wedged worker.
  if (process.platform !== 'win32') {
    try { process.kill(-process.pid, 'SIGKILL') } catch {}
  }
  killAll()
  process.exit(exitCode)
}

process.on('SIGINT', () => fail('JS test runner interrupted (SIGINT)', 130))
process.on('SIGTERM', () => fail('JS test runner terminated (SIGTERM)', 143))

function appendTail(tail, chunk) {
  if (chunk.length >= MAX_STDERR) return chunk.subarray(chunk.length - MAX_STDERR)
  const combined = Buffer.concat([tail, chunk])
  return combined.length > MAX_STDERR
    ? combined.subarray(combined.length - MAX_STDERR)
    : combined
}

function formatFailure(code, signal, stderrBuf) {
  const status = signal ? `signal ${signal}` : `exit ${code}`
  const text = stderrBuf.toString('utf8').trim()
  if (!text) return `JS test worker failed (${status})`
  return `JS test worker failed (${status}): ${text.slice(-2000)}`
}

function safeSend(child, msg, onError) {
  if (!child.connected) {
    onError(new Error('JS test worker IPC channel closed'))
    return
  }
  child.send(msg, err => {
    if (err) onError(err)
  })
}

function runWorkerOnce(initialTask) {
  return new Promise(resolveWorker => {
    let deadline = performance.now() + suiteTimeoutMs
    const child = spawn(execPath, [...stackFlags, worker, bundle], {
      // Stay in the coordinator's process group so outer cancellation
      // reaches every worker even when the coordinator is unresponsive.
      stdio: ['ignore', 'ignore', 'pipe', 'ipc']
    })
    children.add(child)
    let stderrTail = Buffer.alloc(0)
    child.stderr.on('data', chunk => {
      stderrTail = appendTail(stderrTail, chunk)
    })
    let timer = null
    let shutdownTimer = null
    let finished = false
    const clearTimers = () => {
      if (timer !== null) { clearTimeout(timer); timer = null }
      if (shutdownTimer !== null) { clearTimeout(shutdownTimer); shutdownTimer = null }
    }
    // Worker startup counts towards its first suite's deadline.
    let phase = 'startup'
    const checkDeadline = () => {
      const remaining = Math.ceil(deadline - performance.now())
      if (remaining <= 0) return fail(`JS test worker timed out (${phase})`)
      if (timer === null) {
        timer = setTimeout(() => {
          timer = null
          checkDeadline()
        }, remaining)
      }
      return true
    }
    const requestShutdown = () => {
      if (timer !== null) { clearTimeout(timer); timer = null }
      finished = true
      shutdownTimer = setTimeout(() => {
        killChild(child)
        fail('JS test worker timed out during shutdown')
      }, SHUTDOWN_TIMEOUT_MS)
      if (child.connected) child.send(null, () => {})
    }
    const dispatch = () => {
      if (failed) return
      let task = null
      if (initialTask !== undefined) {
        task = initialTask
        initialTask = null
      } else if (nextTask < tasks.length) {
        task = tasks[nextTask++]
      }
      if (task !== null) {
        phase = `suite ${task.idx}`
        if (!checkDeadline()) return
        safeSend(child, task, err => {
          if (!failed) fail(err.message)
        })
      } else {
        requestShutdown()
      }
    }
    checkDeadline()
    child.on('message', msg => {
      if (failed || !msg) return
      if (!checkDeadline()) return
      if (msg.ready) {
        dispatch()
      } else if (typeof msg.done === 'number') {
        clearTimers()
        if (isolate) requestShutdown()
        else {
          deadline = performance.now() + suiteTimeoutMs
          dispatch()
        }
      }
    })
    child.on('error', err => {
      clearTimers()
      children.delete(child)
      fail(err instanceof Error ? err.message : String(err))
    })
    child.on('close', (code, signal) => {
      clearTimers()
      children.delete(child)
      if (failed) { resolveWorker(); return }
      if (!finished || code !== 0 || signal) {
        fail(formatFailure(code, signal, stderrTail))
        return
      }
      if (stderrTail.length > 0) {
        try { writeSync(2, stderrTail) } catch {}
      }
      resolveWorker()
    })
  })
}

async function runSlot() {
  if (!isolate) {
    await runWorkerOnce(undefined)
    return
  }
  while (!failed && nextTask < tasks.length) {
    const task = tasks[nextTask++]
    await runWorkerOnce(task)
  }
}

await Promise.all(Array.from({ length: workerCount }, runSlot))
