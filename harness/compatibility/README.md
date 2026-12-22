# Stag 1 compatibility inventory

From Stag 2, initialise the Sink submodule, set `STAG_ROOT` to the clean Stag 1 checkout pinned in [bootstrap/pins](../../bootstrap/pins) and build the Stag 1 CLI (`(cd "$STAG_ROOT" && nix develop -c dune build bin/stag/main.exe bin/stag_build/main.exe)`). Use a clean Stag checkout so Dune only sees the intended inputs.

```sh
mkdir -p _build
node harness/compatibility/inventory.mjs > _build/inventory.json
```

The adapter builds the OCaml inline test runners in the pinned flake and asks each runner to list its registered tests. Set JOBS to control build parallelism. The JSON records each test's source location, description and runner. Source locations are stable within one pin. A change of pin requires reviewing the mapping again.

The Linux baseline contains 3,705 registered inline tests in 22 runners and 73 tracked cram scripts. On other platforms the inventory records the skipped Linux runner. The cram list includes conditional tests even when they would be disabled on the current host. For example, the LLVM runtime code generation count test requires STAG_GC_DEBUG to be unset or empty.

The fixture list includes Stag tests, module type cases, LLVM inputs, examples and benchmarks. It excludes the standard library and runtime sources. VS Code exclusions are listed individually. The adapter uses Stag 1's lexer to locate expect declarations in those fixtures and the pinned Sink test sources. It found 237 declarations in the Stag tree and 178 in Sink. The lexer cannot account for generated registrations.

The inventory command is a discovery tool. It does not run tests or give credit for migrated coverage. A single registered test can exercise many cases, platforms, runtimes or target configurations. The release gate in [PLAN.md](../../PLAN.md) still requires those behaviours to be tracked and reproduced.

## Parser iteration

Run all shared implementations and paired interfaces in one Node process. Reuse the compiled parser while checking fixture diagnostics. Rebuild it after changing the syntax library.

```sh
bootstrap/node bootstrap/seed/stag2_build.mjs compile --target=js -o _build/corpus.mjs syntax_corpus
node frontend/syntax_test/corpus/run.mjs _build/corpus.mjs --shared > _build/shared-syntax.json
```

This checks the pinned sources for parser errors and recovery nodes. A clean parse establishes no checker or runtime coverage.

## Shared interpreter fixtures

Use Node 24 and the inventory above. Build the Stag 2 project driver from the revision under test.

```sh
bootstrap/node bootstrap/seed/stag2_build.mjs compile --target=js -o _build/stag2_build.mjs stag2_build
node --test harness/compatibility/result.test.mjs
node harness/compatibility/compare.mjs _build/inventory.json _build/stag2_build.mjs > _build/comparison.json
```

The comparison covers every top-level `tests/*.stag` in pinned Stag 1, including companion interfaces. Each compiler gets a separate temporary project populated directly from Git. The reference runs `stag test` with the Dune suite's interpreter limits and writes any proposed correction to disk. Stag 2 runs `test` on the single target with the same fuel setting. Each child has a five-minute timeout. Set `STAG_COMPARE_TIMEOUT_MS` to adjust the wall-clock limit without changing the instruction budget. Append paths such as `tests/basics.stag` to rerun selected fixtures. Filtered reports set `fullCorpus` to false.

To compare Stag 2's LLVM backend against the same reference interpreter, set `STAG2_JIT` as in the [project instructions](../../README.md) (no `STAG2_RUNTIME` is required) and add `--jit` immediately after the driver path. The JIT has no instruction fuel limit. The per-file process timeout still applies.

The command prints a summary to stderr and exits nonzero for any difference or failed run. JSON includes the host, compiler SHA-256 digests, exact arguments and declaration locations. For each run, stdout, stderr and proposed corrections are base64 encoded. The diagnostics field also renders stderr as UTF-8, preserving any reported positions.

A file passes only if both commands succeed with identical output streams and no proposed corrections. Declaration counts measure the size of affected files. Neither CLI lists individual executed cases on success, so a passing file cannot establish the number of registrations or earn individual case credit. Interface regeneration, the eight expect declarations outside `tests/`, Sink, OCaml and cram coverage remain separate.
