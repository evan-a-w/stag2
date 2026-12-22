# LLVM JIT fixture tests

From the Stag 2 root, set `STAG_ROOT` to the clean, built Stag 1 checkout pinned in `bootstrap/pins`. The test uses Node, LLVM and both pinned runtime archives. The helper build needs a fresh directory. Skip that step when reusing an existing helper built from the same pin and sources.

```sh
mkdir -p _build
nix develop "$STAG_ROOT" -c bash harness/bench/build-host.sh _build/reference
nix shell nixpkgs#llvmPackages.llvm.dev nixpkgs#llvmPackages.llvm nixpkgs#llvmPackages.clang -c bash backends/native/jit/build.sh _build/stag-jit
measure=_build/reference/_build/default/measure/measure.exe
node backends/native/jit/test.mjs _build/stag-jit "$measure"
```

The default test runs `measure.exe ir main.stag` to generate verified LLVM IR directly for each `backends/js_test/*.stag.in` fixture. It uses the bytes after the `ready` line from `measure.exe runtime main.stag` as the expected output. Once the worker is built, this path requires no Clang invocation.

For the full differential check, run

```sh
nix develop "$STAG_ROOT" -c node backends/native/jit/test.mjs _build/stag-jit "$measure" --aot
```

This also checks each fixture against a native executable compiled by Stag 1 at O0. It then compiles and runs the same IR with Clang at O0 for each runtime archive.

Both modes run fixtures in sorted order followed by reverse order in one worker per archive. They compare the combined output byte for byte and verify each program's timing record and exit status. Additional cases check an invalid entry point, a process-wide callback and a nonzero return. The reported wall times include launching the worker or compiling and running the Clang executables. Fixture preparation and reference runs are excluded.

## Running a single Stag 2 executable

Use `stag-jit --exec PROGRAM.ll [ARG...]` with a file emitted by
`stag compile --target=llvm`. The module path becomes `argv[0]` and the guest
receives all following arguments verbatim, including flags. Standard streams
belong to the guest and its exit code becomes the worker status. This mode runs
one trusted program per process. Batch mode rejects calls to libc `exit` so a
guest cannot accidentally terminate the remaining cases.

## Stag 1 native differential corpus

Run the following from the same shell after building the worker and helper above. This needs the development shell for cases that require a linked executable.

```sh
nix develop "$STAG_ROOT" -c node backends/native/jit/corpus.mjs _build/stag-jit "$measure"
```

The runner reads the pinned revision's tracked `tests/*.stag` and `bench/programs/*.stag` programs with their sibling interfaces. The reference tree walker checks each expectation, including repeated checkpoints and trailing output, and records the byte stream for each file. The helper lowers the same sources with their test bodies to verified Stag 1 Core IR. Process-dependent operations, runtime code generation and external declarations select a standalone executable. Ordinary files share one worker per runtime archive. The suite checks that a majority of the expect tests take the ORC path.

Each native program must exit successfully with no unexpected stderr and match the entire reference file's output. The worker's `--offsets` mode records the stdout file position after each module so one file cannot make up for missing output in another. Native output comparison has file granularity. Only the reference run checks individual checkpoint boundaries. This suite covers the Stag fixture corpus, a subset of the LLVM suite. Separate OCaml inline tests, command-line tests and ABI checks remain independent.

Use the worker only for trusted programs that return normally. Separate ORC symbol tables share process state. Run programs with process-wide side effects or callbacks that outlive the module in standalone executables.
