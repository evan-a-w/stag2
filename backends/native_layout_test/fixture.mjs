import { readFileSync } from 'node:fs'

export function matches(rendered) {
  return rendered === readFileSync(new URL('../native/runtime/stag_abi.h', import.meta.url), 'latin1')
}
