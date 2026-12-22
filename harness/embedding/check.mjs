// Run the browser target with just the host capabilities this example uses.
import assert from "node:assert/strict"
import { readFileSync } from "node:fs"
import vm from "node:vm"

let output = ""
const context = vm.createContext({
  __stag_host: { stdout: text => { output += text } },
  TextDecoder,
  TextEncoder
})
const client = new vm.SourceTextModule(readFileSync(process.argv[2], "utf8"), { context })
await client.link(specifier => { throw new Error("Unexpected browser import " + specifier) })
await client.evaluate()
assert.equal(output, "36\n9223372036854775808\n48\n36 36\n48 48\n#NAME #NAME\n28 28\n")
