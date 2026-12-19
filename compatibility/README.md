# Stag 1 compatibility inventory

From Stag 2, set STAG_ROOT and SINK_ROOT to the pinned checkouts as in [the build instructions](../README.md). Build the Stag 1 CLI first. Use a clean Stag checkout so Dune only sees the intended inputs.

```sh
mkdir -p _build
node compatibility/inventory.mjs > _build/inventory.json
```

The adapter builds the OCaml inline test runners in the pinned flake and asks each runner to list its registered tests. Set JOBS to control build parallelism. The JSON records each test's source location, description and runner. Source locations are stable within one pin. A change of pin requires reviewing the mapping again.

The Linux baseline contains 3,705 registered inline tests in 22 runners and 73 tracked cram scripts. On other platforms the inventory records the skipped Linux runner. The cram list includes conditional tests even when they would be disabled on the current host. For example, the LLVM runtime code generation count test requires STAG_GC_DEBUG to be unset or empty.

The fixture list includes Stag tests, module type cases, LLVM inputs, examples and benchmarks. It excludes the standard library and runtime sources. VS Code exclusions are listed individually. The adapter uses Stag 1's lexer to locate expect declarations in those fixtures and the pinned Sink test sources. It found 237 declarations in the Stag tree and 176 in Sink. The lexer cannot account for generated registrations.

This is a discovery tool. It does not run tests or give credit for migrated coverage. A single registered test can exercise many cases, platforms, runtimes or target configurations. The release gate in [PLAN.md](../PLAN.md) still requires those behaviours to be tracked and reproduced.
