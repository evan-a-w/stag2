# Typed to native IR

`Mono.program` accepts checked bodies in dependency order. It creates a
standalone `Native_ir.Program.t` for the entry initialisers. The test driver
in `../native_mono_test/runner` demonstrates the Session and LLVM APIs.

## Representations

* `Mono_key` applies the use site's type witnesses, defaults unresolved
  variables and expands aliases for layout. Static access permissions
  cannot distinguish specialisations. Placement information selects heap or
  region storage. Explicit region targets preserve the caller’s lifetime
  across calls and exclave boundaries.
* `Data` holds an optional SSA register. Unit and other zero-sized values
  have no register. Aggregates travel
  by address and use a caller-provided return destination. Reads copy the
  value, while explicit places retain their original address.
* `Known` holds a function recipe and its already supplied arguments.
  Lexical captures precede user arguments. A saturated call reserves its
  function ID before lowering the body. Self calls jump to block parameters
  after staging aggregate arguments. Tail calls that would expose local
  addresses use ordinary calls.
* `Dictionary` retains projected members as compiler values and stores
  the layout derived from the checked signature. Evidence arguments
  instantiate the contract's abstract types. Packages store cell addresses.
  Construction and projection use the same signature lookup, independent
  of lowering order. Polymorphic slots are rejected until the backend can
  specialise them separately at each projection.
  A dictionary is static only when every member and captured prefix is
  stable across calls. Static values contribute to direct and wrapper
  specialisation keys and consume no runtime arguments. A wrapper whose
  whole prefix is static uses an immortal closure.
* Global initialisers move through uninitialised, running and complete
  states. Re-entering a running initialiser raises `Invalid_argument`.
  Evidence-only reduction tracks active keys so recursion falls back
  to a regular call.
* `Patterns` dispatches on the layout's actual discriminator. Each arm
  receives the payload through its selected case placement. Narrowing a
  structural variant can change its representation, so it is rebuilt.
  Pattern and expression lowering use the layout library's row resolution
  to preserve ordering and shadowed labels. Or-pattern alternatives pass
  their bound variables to a shared continuation.
* `Arrays` uses a length, capacity and traced buffer pointer. Only mixed
  buffers carry a descriptor capacity word before their elements.

The runtime owns GC policy. This library emits typed addresses, allocation
headers, descriptors and slot bitmaps. Shadow frames are planned by the
LLVM backend. The lowering also handles C calls, exception handlers,
coroutine frames and runtime code evaluation.

## Verification

From the repository root, run `nix develop -c make js native-assets`, then
`nix develop -c bash backends/native_mono_test/test.sh` for differential
testing and `nix develop -c bash backends/native_mono_test/bench.sh` for
the map benchmark. The differential scripts also accept `STAG2_BUILD` and
`STAG2` (JS modules or native executables), `STAG2_JIT`, `STAG2_RUNTIME_A`
and `STAG2_RUNTIME_BC` overrides. The benchmark includes process startup, discards one
warm-up run and reports the median of seven executions.
