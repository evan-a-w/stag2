# Stag 2 — Agent Build, Test & Release Guide

## Environment & Submodules
- Run commands inside `nix develop` (provides LLVM 21, `clang`, Node 24, `gnumake`, and prebuilt `STAG2_RUNTIME_A` / `STAG2_RUNTIME_BC` / `STAG2_JIT`).
- In any fresh worktree, initialise the stdlib submodule first:
  ```bash
  git submodule update --init --recursive
  ```
- Whenever `stag-stdlib` is bumped and `Core.*` sources changed, regenerate the embedded prelude via:
  ```bash
  python3 bootstrap/update-stdlib.py
  ```

## Fast Inner-Loop Iteration
- **Keep `STAG_CACHE=1` during development and test runs.** Only set `STAG_CACHE=0` for explicit cold benchmarks, fixed-point seed refreshes, or final self-hosting `cmp` checks.
- **Avoid redundant full `-O2` compiles.** During iteration:
  - Build JS artefacts (`make js`, i.e. `_build/stag2_build.mjs` / `_build/stag2.mjs`) or a `-O0` native `_build/stag2_build` rather than running full `make` (`-O2` `stag2_build` + `stag2`).
  - Only build `_build/stag2` when `cli/app` or end-to-end `stag2` CLI behaviour changed.
  - Run only the targeted test suites for the area you touched, using `-j 8` to `-j $(nproc)` (subject to available RAM).
- **Watch system memory (`free -h`):** never overlap two full native `-O2` self-builds simultaneously.
- **Memory/Parallelism Hygiene:** **NEVER export `NODE_OPTIONS="--max-old-space-size=..."`** over parallel `bootstrap/node` runs (`bootstrap/node` already enforces 4 GiB/process; overriding it across parallel workers can OOM a 27 GiB host). Keep `Workers.reply_slots = 4` (`cli/driver/workers.stag`), and prefer building native `_build/stag2_build` once and running test suites with the native binary (`-j 4` to `-j 8` for lightweight suites).

## What Tests to Run & When

| Area Changed | Required Targeted Verification |
|---|---|
| **Frontend** (`frontend/*`) | `mode_test`, `syntax_test`, `check_test`, `session_test` (JS or `--jit -j N`), plus `language_tests` & `semantics_tests` if language semantics/modes/staging changed. |
| **Native Layout / Mono / IR / LLVM** (`backends/native_{layout,mono,ir,llvm}/*`) | `native_layout_test`, `native_mono_test`, `native_llvm_test`, `backends/native_mono_test/test.sh` (differential + `STAG_GC_DEBUG=1`), `language_tests`, `semantics_tests` (`STAG_GC_DEBUG=1`). |
| **C Runtime / GC / Heap** (`backends/native/runtime/*`) | Rebuild `_build/{libstag_rt.a,stag_rt.bc,libstag_vm.a,libstag_interop.a}`; run `test_runtime.c` (`-Wall -Wextra -Werror`, `-O2` and `ASan+UBSan+LSan`, `STAG_GC_DEBUG=0/1`), `backends/native/vm/test-vm.sh`, and `backends/native/interop/test-interop.sh`. *(No seed refresh or multi-stage self-host needed; relink `_build/stag2_build` against the new `libstag_rt.a` for runtime benchmarks.)* |
| **Tier-0 VM / Interop / JIT** (`backends/native/{vm,interop,jit}/*`, `backends/native_vm/*`) | `native_vm_test`, `backends/native/vm/test-vm.sh`, `backends/native/interop/test-interop.sh`, `backends/native/interop/test-live.sh`. |
| **Driver / Build System / Cache / Parallelism** (`cli/driver/*`, `build_system/*`) | `project_test`, `workspace_test`, `parallel_ir_test`, `build_system/build_app/test.sh`, `build_system/build_app/test-platform.sh`, `check_layers`. |
| **Core Prelude / Stdlib Integration** (`stag-stdlib`, `prelude_source.stag`) | `core_test` / relevant `tests/core/*`, `language_tests`, `semantics_tests`, plus a fresh-project E2E check against the embedded stdlib. |

## When to Refresh `bootstrap/seed/stag2_build.mjs`
- **Do NOT refresh the seed on every intermediate PR.**
- Refresh **only when**:
  1. A change affects binary/cache/JS-FFI compatibility required by `bootstrap/seed/stag2_build.mjs` (e.g. `format_version` bump, `stag-stdlib` Node FFI constructor changes, new compiler primitives used by the compiler itself), **or**
  2. Batching once at the end of a series of compiler PRs.
- Always emit the refreshed seed using `bootstrap/update-seed.sh` (or write directly inside `bootstrap/seed/` so relative ESM imports stay relocatable, verified with fixed-point `cmp` and the relocatable-import check).
- If `stag-stdlib/parallel/node/parallel_node.mjs` FFI constructors changed, bootstrap the first generation from the old seed with `-j 1` (bypassing parallel workers), then run parallel fixed-point verification with the new generation.

## When to Run Self-Host `cmp` & `nix build`
- **Node-free `-O2` self-hosting `cmp`** (`ulimit -s 8192`, `STAG_CACHE=0`, `STAG2_LIBDIR="$PWD"`):
  - Run once before merging changes to compiler codegen, layout, optimisation, binary codecs, or parallel determinism.
  - Skip for C-runtime-only, test-only, or docs-only PRs.
  - When testing layout/codegen changes that affect the compiler binary itself, remember that **Stage 1** (`_build/stag2_build` built by the old seed) compiles the first new-layout binary `s1`, and **Stage 2** (`s1 -> s2`) is the binary whose runtime memory/speed reflects the new layout; `cmp s2 s3` confirms fixed-point self-hosting.
  - Note: `/usr/bin/time -f %M` reports only the single largest process RSS; sample the process tree when measuring multi-worker builds.
- **`nix build` / `nix flake check`:**
  - Skip unless `flake.nix`, Nix packaging, or derivation file sets/dependencies changed.
  - When C runtime build inputs changed and you want a quick packaging sanity check, build only the fast affected derivation (`nix build .#stag-runtime --no-link`), not the full compiler derivation.
