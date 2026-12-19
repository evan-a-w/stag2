# LLVM JIT fixture tests

From the Stag 2 root, set `STAG_ROOT` to the clean, built Stag 1 checkout pinned in `bootstrap/pins`. The test uses Node, LLVM and both pinned runtime archives. The helper build needs a fresh directory. Skip that step when reusing an existing helper built from the same pin and sources.

```sh
mkdir -p _build
nix develop "$STAG_ROOT" -c bash bench/build-host.sh _build/reference
nix shell nixpkgs#llvmPackages.llvm.dev nixpkgs#llvmPackages.llvm nixpkgs#llvmPackages.clang -c bash native/jit/build.sh _build/stag-jit
measure=_build/reference/_build/default/measure/measure.exe
node native/jit/test.mjs _build/stag-jit "$measure"
```

The default test runs `measure.exe ir main.stag` to generate verified LLVM IR directly for each `js_test/*.stag.in` fixture. It uses the bytes after the `ready` line from `measure.exe runtime main.stag` as the expected output. Once the worker is built, this path requires no Clang invocation.

For the full differential check, run

```sh
nix develop "$STAG_ROOT" -c node native/jit/test.mjs _build/stag-jit "$measure" --aot
```

This also checks each fixture against a native executable compiled by Stag 1 at O0. It then compiles and runs the same IR with Clang at O0 for each runtime archive.

Both modes run fixtures in sorted order followed by reverse order in one worker per archive. They compare the combined output byte for byte and verify each program's timing record and exit status. Additional cases check an invalid entry point, a process-wide callback and a nonzero return. The reported wall times include launching the worker or compiling and running the Clang executables. Fixture preparation and reference runs are excluded.

Use the worker only for trusted programs that return normally. Separate ORC symbol tables share process state. Run programs with process-wide side effects or callbacks that outlive the module in standalone executables.
