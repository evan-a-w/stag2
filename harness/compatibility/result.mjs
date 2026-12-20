export function disposition(a, b) {
  if (a.error || a.status !== 0 || a.correction !== null) return 'baseline-failed'
  if (b.error || b.signal || b.status === null) return 'process-failed'
  if (b.correction !== null) return 'expect-mismatch'
  if (b.status !== 0) return 'candidate-failed'
  if (a.stdout !== b.stdout || a.stderr !== b.stderr) return 'output-mismatch'
  return 'file-passed'
}
