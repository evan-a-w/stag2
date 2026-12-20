# Backend comparison, 19 December 2026

Stag 2 generated JS ran 4.6–25 times faster than the same programs in its JS-hosted interpreter. Against the two Stag 1 interpreters the answer depended on the program. For instance, the generated JS sorted 1,000 elements faster than either interpreter, but took longer than both to count characters.

The two JS emitters also differ substantially. Stag 1 generated JS was about 30 times faster on sort and 130 times faster on Fibonacci. Stag 2 currently uses generator calls and an explicit trampoline even for many small operations. Profiling call overhead is a priority before switching the compiler itself to this path.

The earlier quick correctness runs covered all 21 workloads on the Stag 2 JS backend and both hosts of the Stag 2 interpreter. All three configurations passed 18 cases. That snapshot reported three unsupported cases involving polymorphic variants, staging or runtime code generation. The timing comparison below uses eight shared workloads.

## Warm execution

Median milliseconds per operation, lower is better. The first three columns cover Stag 2. The interpreter runs the same verified IR in both host configurations. The native host is an interpreter binary built by Stag 1. The remaining columns use the Stag 1 frontend, including for ORC. All LLVM columns use the C runtime.

| Workload | JS 2 | Interpreter 2 on JS | Interpreter 2 native | JS 1 | Tree walker | Runtime interpreter | LLVM O0 | ORC O0 | LLVM O2 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| fib/20 | 81.9 | 849 | 2605.7 | 0.632 | 132 | 54.9 | 0.115 | 0.0805 | 0.0246 |
| simplify | 1.39 | 8.1 | 58.7 | 0.00823 | 1.66 | 10.3 | 0.0221 | 0.0282 | 0.00614 |
| sort 1000 | 94.9 | 1053 | 4669.9 | 3.16 | 175 | 375 | 1.44 | 1.64 | 1.85 |
| concat_ints/100 | 0.955 | 7.3 | 35.7 | 0.00723 | 0.451 | 0.779 | 0.0297 | 0.0293 | 0.0226 |
| count_char | 62.5 | 287 | 907.6 | 0.0636 | 14.7 | 26.7 | 0.179 | 0.34 | 0.222 |
| field updates | 9.01 | 101 | 163.6 | 0.0589 | 7.25 | 3.27 | 0.062 | 0.0713 | 0.044 |
| array growth | 7.22 | 58.7 | 240.8 | 0.0527 | 9.61 | 3.81 | 0.0787 | 0.0565 | 0.0727 |
| local counter | 3.51 | 86.6 | 162.2 | 0.0374 | 11.7 | 11.2 | 0.114 | 0.162 | 0.0825 |

The native interpreter host took longer than the JS host on all eight cases. The native measurements ran separately, after correcting a stack overflow in the interpreter loop and a crash in syntax traversal. The native timings include interpreter dispatch and allocations. Only the last three columns execute the workload as LLVM machine code.

Each cell uses three warm-up batches followed by five timed batches. All batch results matched, and each timed batch took at least 5 ms. Two interpreter measurements for `concat_ints/100` were rerun after the reference driver was rebuilt. Compilation, startup and result verification are excluded. These were separate runs on a shared Linux x86-64 host with concurrent builds, Node 24.22.2, Clang 19.1.7 for AOT and LLVM 21.1.8 for ORC. Small differences and optimisation-level rankings need a repeat on an idle machine.

## Stag 2 LLVM emission

On the current Stag 2 CLI both experimental backends passed all 21 quick checks, including the two staged power workloads. Each generated module used the [private Stag 2 representation](../../backends/native_emit_test/README.md) and the conservative collector. The ORC worker and Clang consumed the same LLVM IR format.

The table shows median milliseconds per operation on x86-64 Linux. Each row uses one warm-up batch and three measured batches with the full benchmark definitions. The quick mode targets verification. Short batches, automatic retries on coalesced output markers and concurrent builds make small timing differences unreliable.

| Workload | ORC O0 (jit2) | Clang O2 (llvm2) |
| --- | ---: | ---: |
| fib/20 | 0.409 | 0.301 |
| simplify | 0.0617 | 0.0404 |
| sort 1000 | 45.1 | 40.6 |
| concat_ints/100 | 0.0904 | 0.144 |
| count_char | 0.326 | 0.437 |
| field updates | 0.163 | 0.149 |
| array growth | 0.0566 | 0.0835 |
| local counter | 0.0358 | 0.0175 |
| power 16 | 0.00114 | 0.00144 |
| staged power 16 | 8.9e-05 | 3.03e-05 |
| spower 16 | 0.00139 | 0.00248 |

To repeat the quick check after building the worker, run

```sh
nix develop "$STAG_ROOT" -c env BENCH_KB=8000000 bash harness/bench/run.sh \
  --jit "$PWD/_build/stag-jit" --backend jit2 --backend llvm2 \
  --quick > quick-native2.jsonl
```

## Test turnaround

With IR already available, one worker ran 14 fixture invocations in 866 ms with the C runtime. Compiling, linking and running each separately took 5,077 ms. With the Stag runtime the corresponding totals were 642 ms and 4,585 ms. The 5.9× and 7.1× speedups apply to this part of the test run. They include avoiding repeated linking and process launches. They do not predict how long an incremental compiler rebuild will take.

The [native differential corpus](../../backends/native/jit/README.md) ran 213 of 235 expect tests (30 files) through ORC for each of the C and Stag runtimes. The other 22 tests in `code_run.stag` and `splice_scope.stag` needed separate executables for runtime code generation. All 32 files matched the tree walker's output on both runtimes. This is a coverage measurement for the pinned Stag fixture corpus. The timings above come from a separate, smaller batch.

See the [benchmark instructions](README.md) and [ORC fixture test](../../backends/native/jit/README.md). To reproduce the warm sample with the pinned checkout and worker built, run

```sh
nix develop "$STAG_ROOT" -c env BENCH_NATIVE=1 bash harness/bench/run.sh --jit "$PWD/_build/stag-jit" \
  --case fib/20 --case simplify --case 'sort 1000' --case concat_ints/100 \
  --case count_char --case 'field updates' --case 'array growth' \
  --case 'local counter' > warm.jsonl
```
