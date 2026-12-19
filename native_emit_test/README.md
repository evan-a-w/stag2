# Native emission tests

Build the Stag 2 CLI and the LLVM worker following the project README and [worker instructions](../native/jit/README.md). With the pinned Stag 1 checkout in `STAG_ROOT`, run the following from the repository root, using a fresh output directory.

```sh
"$STAG_ROOT/_build/default/bin/stag_build/main.exe" test -js native_emit_test
bash native_emit_test/run.sh _build/stag2.mjs _build/stag-jit \
  "$STAG_ROOT/_build/default/stag_runtime/archive/stag_runtime_archive.a" \
  _build/native_emit
```

The runner uses Stag 2 for both interpretation and LLVM emission. It checks each module’s output byte for byte using the worker’s file offsets across two passes in one worker. The worker verifies every LLVM module before execution.

This experimental target assumes a 64-bit host. It represents each value as one word, including pointers. Closures store a code pointer followed by captures. Tuples, arrays and constructors store a length or tag followed by a pointer to their fields. Arrays also store capacity. A place stores its root slot and a path of field indices. Writes copy the records along that path so earlier values stay unchanged. Strings store a length followed by bytes. Allocations are retained until main exits. The worker accepts an archive but generated modules currently call libc directly. This private representation cannot interoperate with Stag 1 values or C external declarations.

Use only trusted, terminating test programs. Tail calls use LLVM `musttail`. Other calls consume the native stack, unhandled guest exceptions return status 1 without a message, and failed matches and cyclic initialisation abort. The emitter reports unsupported operations at compile time.
