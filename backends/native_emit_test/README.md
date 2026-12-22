# Native emission tests

Build the Stag 2 CLI and the LLVM worker following the [project README](../../README.md) and [worker instructions](../native/jit/README.md). Run the following from the repository root, using a fresh output directory (no Stag 1 checkout or runtime archive is required):

```sh
bootstrap/node bootstrap/seed/stag2_build.mjs test --js native_emit_test
bash backends/native_emit_test/run.sh _build/stag2.mjs _build/stag-jit _build/native_emit
```

The runner uses Stag 2 for both interpretation and LLVM emission. It checks each module’s output byte for byte using the worker’s file offsets across two passes in one worker. The worker verifies every LLVM module before execution.

This experimental target assumes a 64-bit host. It represents each value as one word, including pointers. Closures store a code pointer followed by captures. Tuples, arrays and constructors store a length or tag followed by a pointer to their fields. Arrays also store capacity. A place stores its root slot and a path of field indices. Writes copy the records along that path so earlier values stay unchanged. Strings store a length followed by bytes. The worker accepts an archive but generated modules currently call libc directly. This private representation cannot interoperate with Stag 1 values or C external declarations.

### Memory and calls

The [heap](../native_emit/heap.stag) uses a nonmoving mark-and-sweep collector. A collection becomes due when occupancy reaches twice the last live size plus 4 MiB. Generated functions poll at entry. Primitive helpers can allocate temporary values freely because they finish before the next poll, or tail-call a guest function with the live arguments.

Each suspended caller links a zero-initialised frame of register values. The active callee supplies its closure and argument. Globals are scanned in a separate table. A sorted address index lets the collector trace an interior array-cell pointer even when growth has detached the original backing storage. Tracing is conservative because words carry no type tags. Integers or strings containing an address may keep unrelated allocations alive. Frames can retain dead registers until return. Array storage preserves dropped elements for any existing cell pointers, so its full capacity is scanned. The runtime releases all remaining objects before the worker unloads a module.

Closed functions use static closure records. A known binary primitive takes its first argument directly until a use needs a materialised partial closure. Saturated calls to known functions use a direct entry. Curried entries retain their closure and bound arguments until saturation. The first argument uses the usual argument word. Additional arguments travel in temporary slots at the end of the global root table in this single-threaded runtime. The callee loads and clears those slots immediately after its entry poll, before any other guest calls. Self tail calls transfer all arguments before polling and branching to the loop header. Other tail calls use LLVM `musttail`. Non-tail calls consume the native stack.

Use only trusted, terminating test programs. Standalone unhandled guest exceptions and runtime faults return status 1. The test runner reports their messages through checkpoints. [The cycle probe](ir/main.stag) covers a verified cyclic global that the source checker rejects. It checks that a catch-all cannot suppress a runtime fault and that the worker runs another module afterwards. The emitter reports unsupported operations at compile time.
