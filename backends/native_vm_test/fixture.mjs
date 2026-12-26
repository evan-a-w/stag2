import { readFileSync } from 'node:fs'

export function matches(rendered) {
  return rendered === readFileSync(new URL('../native/vm/stag_vm_format.h', import.meta.url), 'latin1')
}
