# Cross-backend benchmarks

See [measured performance across nine configurations](RESULTS.md) for warm execution and LLVM test turnaround.

Use the clean, built Stag 1 checkout named in [the bootstrap instructions](../../README.md).
Run from the Stag 2 root on Linux or macOS with Python 3.10+, Node, GNU `timeout` (from `nixpkgs#coreutils`) and the Stag 1 development shell.

```sh
export STAG_ROOT=/absolute/path/to/stag
nix develop "$STAG_ROOT" -c bash harness/bench/run.sh --quick > smoke.jsonl
nix develop "$STAG_ROOT" -c bash harness/bench/run.sh --case fib/20 --case "sort 1000" --case count_char > times.jsonl
```

The wrapper verifies the pin, builds a small OCaml driver in an archive of Stag 1, and compiles the Stag 2 CLI and interpreter driver. The pinned repository remains unchanged. Set `BENCH_NATIVE=1` to include the experimental native interpreter host. Building the native host takes several minutes. It is slower than the JS host in the measured workloads. Set `BENCH_KB`, `BENCH_JOBS` or `BENCH_SECONDS` to change the virtual memory limit, Dune job count or suite timeout. Each compilation and execution has a separate `--limit` in seconds. Long interpreted cases can require `--limit 1800` and a larger suite timeout when fully warmed.

Use repeated `--backend` flags to select runners. With no selection the default matrix includes all enabled Stag 1 backends, both JS emitters and the enabled interpreter hosts. Request the experimental Stag 2 LLVM backends explicitly.

```sh
nix develop "$STAG_ROOT" -c bash harness/bench/run.sh --quick --backend jit2 --backend llvm2 --jit _build/stag-jit
```

Build the [worker](../../backends/native/jit/README.md) and C11 runtime first with `nix develop -c make _build/stag-jit _build/libstag_rt.a _build/stag_rt.bc`. `llvm2` links the archive and `jit2` loads the bitcode. Set `STAG2_RUNTIME_A` and `STAG2_RUNTIME_BC` to override those paths. Timings include collection work by the precise, non-moving collector.

| Runner | Execution |
| --- | --- |
| treewalk, runtime | Stag 1 tree walker and runtime-memory interpreter |
| js1, js2 | Node running JS emitted by Stag 1 and Stag 2 respectively |
| llvm0, llvm | Stag 1 LLVM with the C runtime at O0 and O2 respectively |
| jit | Optional ORC worker, enabled by `--jit /absolute/path/to/jit` |
| jit2, llvm2 | Stag 2 LLVM IR via the ORC worker (`--jit`) or Clang at O2 |
| interp2, native2 | Stag 2 interpreter hosted by Stag 1 JS and native code respectively |

## Reading the JSON Lines

Each row records one case and backend. Validate the exit status. An unexpected result, dropped or coalesced timing markers, program failure or timeout produces an error row and a nonzero exit. Unsupported pairs have their own rows.

* `prepare_ms` covers compilation including process launch, or interpreter launch and checking through the ready marker. For ORC the relevant compiler emits LLVM IR directly. The `llvm2` preparation time also includes Clang compilation and linking.
* `startup_ms` covers launch of the compiled program or the interpreter's post-check initialisation up to the first batch. It is null when readiness and the first batch arrive together. ORC startup includes JIT compilation. The worker reports its own `jit_compile_us` and `jit_run_us` separately. The latter includes all batches and verification.
* `samples_ms` contains wall times of measured batches. `us` is the median divided by the batch size in microseconds per operation. Default measurement uses three full warm-up batches and five measured batches. Change these with `--warmups` and `--samples`. The `--quick` smoke check uses a single warm-up operation followed by three measured batches for short cases and a single cold batch for the million-step loops and calls. Keep smoke and warmed results separate. The driver retries coalesced markers and short warmed batches with four times the work, up to three retries. A `short_batch` flag means at least one final sample took less than 5 ms. Treat those timings as low confidence.

The host timestamps line-buffered markers on a pseudo-terminal with a monotonic clock. Batches include a tail-recursive loop, an indirect call via a mutable array to discourage hoisting, and marker overhead. Optimisers can still simplify the workloads, notably LLVM O2 reducing the counting loop to arithmetic. Inspect raw samples and rerun on an idle machine before drawing timing conclusions. Cases run in separate processes.

## Coverage

The suite contains 21 workloads. Three additional cases cover field updates through a pointer, dynamic array growth and a mutable local module captured by a closure. The harness extracts every pinned `let%bench` body and argument plus the standalone `calls` workload. It checks the last result of each batch after the stop marker, including warm-ups. The field workload checks both fields in order. The array workload hashes the length and every element after growth. It checks a preorder digest of the simplified expression including tags, payloads and evaluation result. It also hashes every concatenated byte and every list element in order against independent Python expectations, and executes the code built by `spower` outside the timed region. JS in Stag 1 erases runtime quotes. The ORC worker cannot run the code-generation library used to verify runtime quotes, which requires a linked executable. Stag 2 runs the classify workload with polymorphic variants. Ordinary and staged powers use the same full source definitions. The Stag 2 emitters represent quoted code as callable closures.

To reuse built runners, see `python3 -B harness/bench/run.py --help` for runner options. Use the same pinned development shell and set `STAG_JIT_LIB` to the built `lib/jit/runner/stag_jit_runner.so` for native code verification.
