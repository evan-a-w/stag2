# Stag 2

A compiler written in Stag, under development. See [the plan](PLAN.md) and [the code design](DESIGN.md). Stag 1 currently builds the compiler. The checked-in JS seed and the self-hosting fixed point are still to come.

## Running the compiler

Use a clean checkout of [Stag](https://github.com/evan-a-w/stag) at the revision in [bootstrap/pins](bootstrap/pins). The commands below assume the compiler repository is the current directory and Node is on PATH.

```sh
export STAG_ROOT=/absolute/path/to/stag
(cd "$STAG_ROOT" && nix develop -c dune build bin/stag/main.exe bin/stag_build/main.exe)
build="$STAG_ROOT/_build/default/bin/stag_build/main.exe"
mkdir -p _build
"$build" compile --target=js stag2 -o _build/stag2.mjs
printf 'let twice f x = f (f x)\nlet _ = print_int (twice (Int.add 1) 40)\n' > _build/example.stag
bootstrap/node _build/stag2.mjs check _build/example.stag
bootstrap/node _build/stag2.mjs run _build/example.stag
bootstrap/node _build/stag2.mjs compile --target=js -o _build/example.mjs _build/example.stag
node _build/example.mjs
```

[`bootstrap/node`](bootstrap/node) runs a JS-hosted tool with a deep stack: the hosted compiler recurses over syntax trees, and its JS frames overflow Node's default stack on inputs such as a 256-element list literal. Use it for `stag2.mjs` and `stag2_build.mjs`; generated programs run under plain `node`.

Commands accept explicit .stag and .stagi files. The parse command reports syntax errors without typechecking. The current subset supports functions, tuples, records, variants, pattern matching, lists, arrays, boxes, mutable bindings, writable pointers, exceptions, nested modules, aliases and signatures. The checker tracks stage, provenance, locality and access, including across module interfaces. Mode inference and layout checking are still under development. Stag 2 checks and applies functors, with gaps in recursive and cross-unit applications. It executes expression macros, evaluates splices, and checks generated declarations. The bootstrap check runs the compiler's own `macros_test` project under Stag 2. Stag 1 still builds the compiler, including the Sink bindings in `build_system/workspace/files.stag` and the generated mode tables in `frontend/mode/axis.stag`. Keep Stag 1 as the reference for program validity. The interpreter, JS emitter and experimental LLVM emitter consume the same verified IR. The interpreter and JS emitter initialise globals on first demand and force the remaining bindings in source order.

Build the project driver with `"$build" compile --target=js stag2_build -o _build/stag2_build.mjs`. Run it with Node from a directory in a Stag project. It accepts `build`, `bench [FILTER ...]`, `test [--jit|-fuel N] [NAME ...]`, `promote`, `exec [--jit] NAME` and `compile --target=js|--target=llvm -o OUT NAME`. It currently uses a Node adapter for filesystem discovery. Per-file interfaces work. Whole-library interfaces remain unsupported. JS compilation links `[@@js]` declarations using `js_externals` from the target and its dependencies. See the [standard library notes](bootstrap/stdlib.md) for Core coverage.

Run `test` without names for all libraries and test targets, or give specific target names. Each file starts with fresh globals. Tests in that file share state in source order. Use `-fuel N` to limit interpreter steps separately for initialisation and each test. A mismatch writes a proposed source file under `_stag/` with the suffix `.corrected`. Review the changes before running `promote`, which verifies both the original source and the proposed correction against their saved digests before replacing each file. Rerunning tests clears old proposals for the selected files.

The in-memory project planner and incremental workspace are also available as libraries. The CLI currently constructs a fresh workspace per invocation. Staging, the full mode and module systems, native emission and editor tooling remain future milestones.

## Benchmarks

Use `bootstrap/node _build/stag2_build.mjs bench [FILTER ...]` in a Stag project. It selects `let%bench` cases by substring, evaluates each selected argument once and reports the median of five timed batches. The runner initialises targets with selected cases and discards program output during benchmarking. These timings measure the Stag 2 interpreter. See [the comparison harness](harness/bench/README.md) to compare the same workloads across interpreters, generated JS and LLVM.

Parameter labels use the argument's source text with whitespace collapsed and a 40-byte limit, following the Stag 1 compiled convention. Stag 2 validates all labels in each target before filtering, so a duplicate can fail a target even when the filter excludes it. Stag 1 detects parameter collisions while preparing matching groups.

## LLVM JIT test host

With the pinned runtime archives built, run the optional batch comparison from the repository root. It uses LLVM 21 and Node 24.

```sh
mkdir -p _build
nix shell nixpkgs#llvmPackages.llvm.dev nixpkgs#llvmPackages.llvm nixpkgs#llvmPackages.clang -c bash backends/native/jit/build.sh _build/stag-jit
nix develop "$STAG_ROOT" -c bash harness/bench/build-host.sh _build/reference
measure=_build/reference/_build/default/measure/measure.exe
node backends/native/jit/test.mjs _build/stag-jit "$measure"
nix develop "$STAG_ROOT" -c node backends/native/jit/corpus.mjs _build/stag-jit "$measure"
```

`_build/stag-jit RUNTIME.a PROGRAM.ll...` executes trusted, normally returning programs sequentially at code generation level O0. It writes guest output to stdout and per-program compilation time, execution time and status to stderr. A nonzero return stops the batch. Use the standalone executable path for process effects, callbacks that outlive a program, timeouts and crashes. JIT symbol isolation does not isolate process state.

For Stag 2 programs, use the project driver with the built worker and a runtime archive.

```sh
export STAG2_JIT="$PWD/_build/stag-jit"
export STAG2_RUNTIME="$STAG_ROOT/_build/default/c_runtime/libstag_rt.a"
bootstrap/node _build/stag2_build.mjs test --jit
bootstrap/node _build/stag2_build.mjs exec --jit my_executable
```

Use these commands in a project containing supported Stag 2 sources. The project driver emits LLVM IR and batches test files within a target. Each file gets its own globals and the same expectation checks and promotion workflow as interpreted tests. The worker has a two-minute batch timeout. This experimental backend uses a private 64-bit representation and a [conservative, nonmoving collector](backends/native_emit_test/README.md). Use it only for trusted code.

The [reference JIT fixture suite](backends/native/jit/README.md) uses Stag 1 to emit IR. It checks both runtime archives and repeats programs in reverse order. Add `--aot` with Clang on PATH to compare against linked executables and time both paths.

## Verification

```sh
"$build" build
"$build" test
"$build" test -js
bootstrap/check.sh
"$build" compile --target=js syntax_corpus -o _build/corpus.mjs
node frontend/syntax_test/corpus/compare.mjs "$STAG_ROOT" _build/corpus.mjs
node frontend/syntax_test/corpus/run.mjs _build/corpus.mjs > _build/corpus.json
```

With `STAG2_JIT` set, the shell check also exercises native emission and project tests against both runtime archives. The shell check builds the compiler under Stag 1, runs it under Node and executes the JS it generates for sample programs. It also checks compiler dependencies and tests diagnostics, sealing, byte strings, initialisation, recursion and or-patterns. Fixtures compare the interpreter and emitted JS with Stag 1 on exceptions, local and global pointers in a single record, and element pointers that outlive array reallocation. Running tests under both Stag 1 backends helps distinguish compiler errors from host differences.

[Sink](https://github.com/evan-a-w/sink) is vendored unchanged under vendor/sink. Set SINK_ROOT to a local clone when running bootstrap/check.sh to compare it with the pinned Git tree. Only the library sources are needed to build. To refresh, run `SINK_ROOT=/path/to/sink bootstrap/update-sink.sh COMMIT` from the repository root. The script checks the old and new trees against Git archives. Review the diff including removals and commit `bootstrap/pins` and `vendor/sink` together. The current pin includes `Sink.Let_syntax` from the `stag2-macros` branch.

The [Stag standard library](https://github.com/evan-a-w/stag-stdlib) (`stdlib/prelude` and `stdlib/core`) is vendored unchanged under `vendor/stdlib`. Set `STDLIB_ROOT` to a local clone when running `bootstrap/check.sh` to compare it with the pinned Git archive. To refresh, run `STDLIB_ROOT=/path/to/stag-stdlib bootstrap/update-stdlib.sh COMMIT` from the repository root, which updates `vendor/stdlib`, `bootstrap/pins` and `frontend/check/prelude_source.stag`. Regenerating `frontend/check/prelude_source.stag` with `python3 -B bootstrap/update-stdlib.py` works offline directly from `vendor/stdlib`.
