# Stag 2

A compiler written in Stag, under development. See [the plan](PLAN.md) and [the code design](DESIGN.md). Stag 2 builds native tools from a checked-in JS seed ([bootstrap/seed/stag2_build.mjs](bootstrap/seed/stag2_build.mjs)). Stag 1 is optional and used only as a reference for compatibility and benchmarks.

## Getting the sources

Clone with the two pinned Git submodules.

```sh
git clone --recurse-submodules https://github.com/evan-a-w/stag2.git
cd stag2
```

For an existing checkout, run `git submodule update --init --recursive` after pulling or switching branches. This fetches [Sink](https://github.com/evan-a-w/sink) into `sink/` and the [Stag standard library](https://github.com/evan-a-w/stag-stdlib) into `stag-stdlib/`. Once both are present, the bootstrap works offline. GitHub's source archives omit submodule contents.

## Building with Nix

On macOS or Linux, use a recent Nix with flakes enabled and support for `inputs.self.submodules` (Nix 2.27 or newer). From the recursive checkout, build both tools and run a small program.

```sh
nix build
mkdir -p _build
printf 'let _ = print_int 42\n' > _build/hello.stag
./result/bin/stag2 run _build/hello.stag
./result/bin/stag2_build test --jit project_test
```

The package includes the LLVM 21 JIT worker and Clang linker. The installed commands `stag` and `stag-build` are aliases for `stag2` and `stag2_build`. They work outside a development shell. For example, using the file above:

```sh
./result/bin/stag run --jit _build/hello.stag
./result/bin/stag compile --target=native -o _build/hello _build/hello.stag
./_build/hello
```

Both drivers accept one of `-O0`, `-O1`, `-O2` or `-O3` for native compilation and JIT execution. `compile --target=native` and `bench` (`--native` / `--jit`) default to `-O2`. For faster startup, `run --jit`, `exec` (`--native` / `--jit`) and `test` (`--native` / `--jit`) default to `-O0`. For example, use `stag-build exec -O2 demo` or `stag-build exec --jit -O2 demo` to run LLVM’s optimisation passes before execution. `compile --target=llvm`, `--js`, `--interpreter`, and `build` reject optimisation flags. Pass the desired level to Clang when compiling emitted LLVM IR separately.

For a project executable named `demo`, `stag-build exec demo` compiles and runs a cached native binary (use `--jit`, `--js`, or `--interpreter` to pick another backend), and `stag-build compile --target=native -o ./demo demo` writes a standalone binary. Parent directories for `-o` are created automatically once checking and compilation succeed. Without `-o`, native project builds write to `_build/demo` under the project root. Use `--target=llvm` for textual LLVM IR. Native compilation targets the local 64-bit host. Use trusted programs only. Native executables support guest arguments, binary files and standard streams. When linking emitted LLVM IR manually, include `_build/libstag_rt.a -pthread -lm` for POSIX I/O. The packaged linker and worker supply this adapter automatically.

`stag-build test`, `stag-build bench`, `stag-build exec`, `stag-build build` and `stag-build compile` all accept `-j N` / `--jobs N` / `--jobs=N` and default to the host CPU count. `stag-build test` defaults to cached AOT `--native` (`-O0`), and also supports `--jit`, `--js` / `-js`, and `--interpreter` (`-fuel N` implies `--interpreter`). `stag-build bench` defaults to cached AOT `--native` (`-O2`), and also supports `--jit` and `--interpreter` (pass `--` before benchmark filters starting with `-`). The driver reports test results in target and file order and checks for conflicting corrections before writing them.

At `-O1`..`-O3` (including default `-O2` builds for `compile --target=native` and `bench`), AOT native builds default to **`--codegen-units auto --lto thin`** whenever a ThinLTO-capable linker is available (`ld.lld` on Linux via `STAG2_LD` or probed `-fuse-ld=lld`, or Apple `ld` on Darwin), falling back gracefully to a single LLVM module with `--lto none` on non-Nix Linux hosts using GNU `ld.bfd`. At `-O0`, AOT native builds default to `--codegen-units auto --lto none`. On any AOT native command (`compile --target=native`, `test --native`, `bench --native`, `exec --native`), pass **`--codegen-units 1`** or **`--codegen-units N`** (up to 256) and **`--lto none`** or **`--lto thin`** as explicit overrides (`--fast-build` is an alias for `--codegen-units auto`; 1-unit builds skip ThinLTO automatically). Compiled object files are cached content-addressed under `$STAG_CACHE_DIR/native/obj/` (alongside the ThinLTO linker cache under `$STAG_CACHE_DIR/native/thinlto/`), with stable semantic symbol names and fixed hash-based unit bucketing so editing one file reuses unchanged `.o` units across incremental rebuilds.

For development, `nix develop` supplies Git, Make, Node.js 24, Clang 21, wrapped `ld.lld` on Linux (`STAG2_LD`), and the JIT worker. Run `make` in that shell to build into `_build/`. Outside Nix, set `STAG2_JIT`, `STAG2_CLANG`, or `STAG2_LD` if those tools aren't on PATH.

### Cross-compilation

Both `stag2 compile` and `stag-build compile` accept explicit OS targets (`--target=native-windows`, `--target=native-posix`, `--target=llvm-windows`, `--target=llvm-posix`, or two-argument `--target <VALUE>`) together with native toolchain overrides:

- `--target-triple <TRIPLE>` / `--sysroot <DIR>` / `--cc <PATH>` / `--ld <PATH|NAME>` / `--runtime <PATH>`
- `-I <DIR>` / `--c-include <DIR>` (repeatable), `-L <DIR>` / `--lib-dir <DIR>` (repeatable), `--cc-arg <ARG>` (repeatable)

Target-specific environment defaults use `STAG2_WINDOWS_*` or `STAG2_POSIX_*` (`CLANG`, `LD`, `RUNTIME_A`, `INCLUDE_PATH`, `LIBRARY_PATH`). Cross builds exclude host runtime, linker and compiler search paths. For a same-OS cross build with `--target-triple` or `--sysroot`, specify `--runtime` or the target-specific `RUNTIME_A` variable.

On `x86_64-linux`, build the local tools first. The MinGW/UCRT shell supplies the Windows x64 toolchain and runtime. If you installed the packaged tools, substitute `stag2` and `stag-build` for the two local executables.

```sh
nix develop -c make
nix develop .#windows-cross
./_build/stag2 compile --target=native-windows -o hello.exe hello.stag
./_build/stag2_build compile --target=native-windows -o app.exe demo
```

## Running the compiler

From the repository root, run `make` in `nix develop`. The build needs GNU Make 4.3 or later, Node.js 24, Clang and LLVM 21 (including `llvm-config`, `llvm-link` and `llvm-ar`). Make checks the Node host adapter and pinned submodules. The seed builds the native project driver, which then builds the compiler without Node. Both builds use `-O2`.

```sh
make
printf 'let twice f x = f (f x)\nlet _ = print_int (twice (Int.add 1) 40)\n' > _build/example.stag
_build/stag2 check _build/example.stag
_build/stag2 run _build/example.stag
_build/stag2 compile --target=js -o _build/example.mjs _build/example.stag
node _build/example.mjs
```

[`bootstrap/node`](bootstrap/node) sets a deep stack and a default V8 old-space limit of 4096 MiB. Make raises the bootstrap limit to 12288 MiB when building JS tools or bootstrapping the native driver unless `NODE_OPTIONS` explicitly overrides that limit. Allow memory for LLVM and the native compiler too. Use `make js` to build just the JS tools, then run them with `bootstrap/node _build/stag2.mjs` or `bootstrap/node _build/stag2_build.mjs`.

Use `run [--jit] FILE... -- ARG...` or `exec [--jit] NAME -- ARG...` to pass arguments to a guest. Pass arguments directly to a compiled executable. Only arguments following the first `--` appear in `argv ()`. Both commands read standard input with `read_line ()`, which returns `None` at end of input.

Commands accept explicit .stag and .stagi files. The parse command reports syntax errors without typechecking. The current subset supports functions, tuples, records, variants, pattern matching, lists, arrays, boxes, mutable bindings, writable pointers, exceptions, nested modules, aliases and signatures. The checker tracks stage, provenance, locality and access, including across module interfaces. Mode inference and layout checking are still under development. Stag 2 checks and applies functors, with gaps in recursive and cross-unit applications. It executes expression macros, evaluates splices, and checks generated declarations. Stag 2 builds and tests itself under Node, including the Sink bindings in `build_system/workspace/files.stag`, the generated mode tables in `frontend/mode/axis.stag` and `macros_test`. Stag 1 remains available as an optional reference for program validity. The interpreter and JS emitter share executable IR. Native compilation specialises typed bodies, verifies native IR and emits LLVM. The interpreter and JS emitter initialise globals on first demand and force the remaining bindings in source order.

Files in the same library can refer to each other. For example, `a.stag` can define a function that calls `B.g` while `b.stag` defines `g` in terms of `A.f`. The checker infers the group together. Either file can have a `.stagi` interface, which limits what its peers can see. Dependencies between libraries must remain acyclic.

A recursive group cannot force an uninitialised value. The `initialisation` diagnostic shows the dependency path across files. A quotation can refer to a function in a peer file, but a splice that needs to execute it during checking reports `splice-cycle`.

`make stag2_build` builds the native project driver, worker and runtime. `make stag2` also builds the native compiler. `make clean` removes both native and JS tools, the worker, archive and bitcode, preserving the project cache and other build outputs.

Run the freshly built project driver `_build/stag2_build` from a directory in a Stag project. It accepts `build`, `bench [--interpreter] [FILTER ...]`, `test [--js|--jit|-fuel N] [-j N] [NAME ...]`, `promote`, `exec NAME [-- ARG...]`, `exec --jit NAME [-- ARG...]` and `compile [-j N] --target=js|--target=browser|--target=llvm|--target=native [-o OUT] NAME`. The host library selects Node for bootstrap builds and POSIX for native tools. `build` checks every supported platform of a target with platform selections, including transitive ones. `bench` uses the native JIT by default. Executable builds support per-file interfaces. Whole-library interfaces are available for separate checking only. JS compilation links `[@@js]` declarations using `js_externals` from the target and its dependencies. See the [standard library notes](bootstrap/stdlib.md) for Core coverage.

Run `test` without names for all libraries and test targets except those listed in `manual_tests`, or give specific target names. Each file starts with fresh globals. Tests in that file share state in source order. Use `-fuel N` to limit interpreter steps separately for initialisation and each test. A mismatch writes a proposed source file under `_stag/` with the suffix `.corrected`. Review the changes before running `promote`, which verifies both the original source and the proposed correction against their saved digests before replacing each file. Rerunning tests replaces old proposals for completed files. Skipped tests retain their proposals while their source is unchanged.

The in-memory project planner and incremental workspace are also available as libraries. Use `Workspace.Files.against_interfaces` to check a target against the public interfaces of its dependencies. This skips implementations hidden by a file or library interface. A splice that needs a hidden implementation reports `interface-only`. The result cannot be executed. The CLI currently constructs a fresh workspace per invocation.

### Native tools

After `make`, check the host adapters and exercise both native commands without Node on PATH.

```sh
bash bootstrap/test-host.sh
```

Use `_build/stag2` and `_build/stag2_build` directly. For `test --js` and resolving bare JavaScript package imports, put Node.js 24 on PATH or set `STAG2_NODE`. Native execution uses neither Node nor a JS launcher. The tools look for assets in `../lib/stag2`, the parent directory, and the executable directory, in that order. Set `STAG2_LIBDIR` to the source root for tools built elsewhere.

## Generated local bindings

Use `Stag.Binder.fresh` when a macro needs a private local. The string is a hint. Two calls with the same hint produce different identities. Pass the same token to `Stag.Expr.let_fresh` and `Stag.Expr.bound`.

```stag
module E = Stag.Expr

let twice input =
  let tmp = Stag.Binder.fresh "tmp" in
  E.let_fresh tmp input
    (E.apply (E.var "Int.add") [E.bound tmp; E.bound tmp])

let double tmp = .~(twice (E.var "tmp"))
```

Here `E.var "tmp"` refers to the caller's parameter. The generated binding evaluates that input once. It is immutable and nonrecursive, so the token is in scope only in the body. An unbound token raises a splice diagnostic. Use `Stag.Binder.hint` for display and the existing string-based constructors for names that should resolve by spelling.

## Macro diagnostics

A named `let%apply` macro can opt into source locations by accepting `Stag.Located.t` and returning `Stag.Expansion.t`. Inline functions retain the expected type `Stag.Expr.t -> Stag.Expr.t`, so unqualified constructors still resolve.

```stag
let advise (tree : Stag.Located.t) =
  match Stag.Located.children tree with
  | [rhs; _] ->
    let note = (Stag.Located.binding_span tree, "binding here") in
    let warning = Stag.Diagnostic.At (Stag.Located.span rhs, "check value", [note]) in
    Stag.Expansion.Expand (Stag.Located.syntax tree, [warning])
  | _ -> Stag.Expansion.reject (Stag.Diagnostic.at Stag.Span.Synthetic "expected a let")

let answer = let%apply.advise total = 42 in total
```

This example warns at `42`, adds a note at `total` and evaluates to 42. `Located.syntax` returns the expression and `Located.children` gives its immediate expression children in source order. For a let binding these are the right-hand side and the body. `Located.span` covers the expression. `Located.binding_span` points to the name of a let binding and returns `Stag.Span.Synthetic` when there is no name. Synthetic locations point to the macro invocation when reported.

Use `Stag.Expansion.emit syntax` for a successful expansion without warnings. `Stag.Expansion.Reject (first, rest)` reports one or more errors and stops expansion. Each diagnostic can carry related locations. Source handles belong to the current invocation.

## Inspecting quoted code

`Stag.Code.typed` returns a `Stag.Typed.Expr.t` after the checker has elaborated the quotation. It never executes the quoted expression. A macro can inspect syntax-only code, including a reference to a runtime parameter.

```stag
module E = Stag.Typed.Expr
module R = Stag.Typed.Reference

let global q =
  match Stag.Code.typed q with
  | E.Node (_, _, _, *(E.Var (R.Global r, _))) -> Some r
  | _ -> None

let same_global a b =
  match global a, global b with
  | Some x, Some y -> Stag.Value_ref.equal x y
  | _ -> false
```

Compare resolved references within one program using `equal` in `Stag.Value_ref`, `Type_ref`, `Constructor_ref` or `Field_ref`. Display names alone cannot distinguish shadowed bindings. Local numbers and generic variable numbers each have their own scope within one inspection.

The compiler and the snapshot share descriptor definitions and traversal order through `Stag.Typed_tree.Make`. The snapshot owns its data. It contains no live solver cells or compiler placement information. To annotate a descriptor explicitly, use `E.desc[E.t, E.pattern, E.binding, E.arm]` for expressions or `E.pattern_desc[E.pattern]` for patterns. In a member pattern `E.Member (_, child)`, the first field is unit in the public snapshot.

A visible node contains a type shape, source origin, representation metadata and boxed descriptor. `Origin.Source` carries a project root, relative path, 64-bit FNV-1a content fingerprint and half-open byte range. The fingerprint can flag stale source and can collide. It is separate from the expansion-local handles used by macro diagnostics.

`Instantiation.Arguments` carries scheme arguments in quantifier order. `Unavailable` means that no final scheme is available, including for primitives. `Stag.Typed.iter` visits expressions in preorder. Structural record extensions visit the new field values before the base. Record updates visit the base first. Match arms and coroutine parameters expose patterns separately. Consumers translating code should reject unsupported forms, including opaque extensions, sealed nodes and unresolved holes.

## Numeric types

An unsuffixed integer has type `int` (signed 64-bit). A decimal with a fractional part or an exponent defaults to `f64`. Use a suffix to choose the width explicitly.

```ocaml
let index = U32.add 1u32 2u32
let delta = I32.sub 1i32 3i32
let ratio = F32.div 1f32 3f32
let scaled = F64.mul 2.5 1e-3
```

`Stag.Layout.size_of` reports one byte for `i8` and `u8`, two bytes for `i16` and `u16`, four bytes for `i32`, `u32` and `f32`, and eight for `i64`, `u64` and `f64`. Runtime slots can be wider than these layout sizes.

- For an N-bit integer, arithmetic wraps modulo 2ᴺ. Literals must fit their type. `of_int` keeps the low N bits. `to_int` sign-extends signed values and zero-extends unsigned values. Shift counts must be nonnegative and less than N. `i64` is distinct from `int`. Both `I64` and `U64` preserve all bits when converting to and from `int`, so `U64.to_int 18446744073709551615u64` yields `-1`.
- Decimal floating-point literals round directly to the selected precision, with ties to even. Overflowing literals are rejected. Underflow can produce signed zero.
- Floating arithmetic rounds after each operation. `add`, `sub`, `mul` and `div` produce canonical NaNs. `neg` and `abs` change only the sign bit and preserve NaN payloads. `F32.to_bits` and `F32.of_bits` use `u32`. The `F64` equivalents use `u64`. Bitcasts preserve NaN payloads and signed zero.
- Literal patterns compare exact bits, so they distinguish `-0f32` from `0f32`. `F32.equal` and `F64.equal` use IEEE equality, which treats the two zeros as equal and returns false for NaN.

## Checking an expression from Stag

A Stag client can depend on `source` and `session` to check a closed expression in memory. For example, the following expects an integer and keeps diagnostic spans relative to the original snapshot.

```ocaml
module E = Session.Expression
let input = Source.Snapshot.create (Source.File_id.create "Orders" "amount")
  "Int.mul 12 3"

let main =
  match E.check (type int) input with
  | Error ds -> Core.List.iter (fun d -> print_endline (Source.Diagnostic.message d)) ds
  | Ok checked ->
    match E.evaluate 100000 checked with
    | Ok amount -> print_int amount
    | Error message -> print_endline message
```

`E.check` uses the expected type during inference. It runs compile-time expansions and leaves runtime evaluation to the caller. `E.warnings` returns the successful check's diagnostics. With `E.check` or `E.check_in`, each `E.evaluate` starts a fresh interpreter with the given instruction budget and no guest I/O. The budget leaves allocation, primitive costs, checking time and wall time unbounded. Run untrusted inputs inside a resource-limited host.

The witness selects an implicit `E.Read` module. Built-in instances cover unit, booleans, characters, strings, integers, fixed-width scalars and nested pairs. They inspect interpreter tags and reconstruct caller values, preserving floating-point bits. A type without an instance is rejected when compiling the client. See `harness/embedding` for a complete example.

Use `E.check_in program ["Orders"] (type int) input` with a successful `Session.Compiler.check` result to bring the public exports of the exact compilation unit `Orders` into scope. An empty path leaves imports available by qualified name. The selected unit's sibling modules still need their ordinary paths from the root. Local bindings can shadow imported values. Only the globals needed by the expression are linked, and each evaluation starts with fresh storage. This operation does not run a module's unrelated top-level effects.

To share live module state, create `let vm = E.instance program print_string` once and use `E.check_live vm ["Orders"] (type int) input`. The output callback is the only host capability enabled. Checking prepares verified code without changing the live instance. Explicit evaluation installs any new definitions, relinking first if another expression changed the instance. It runs the expression each time, while module initialisers run only on first demand. Closures, mutable globals, exception identities and failed initialisations persist within an instance. If execution is interrupted partway through an initialiser, later reads return its failure without repeating effects. The VM does not roll back earlier writes. A callback cannot re-enter the same VM during evaluation.

For inputs whose type can change on edit, use `E.infer_live vm ["Orders"] input`. On success it returns a `Syntax.Literal.Kind.t` and a checked expression. Checking can expand macros, but the runtime entry stays pending. Calling `E.evaluate fuel expression` returns a tagged `Syntax.Literal.t` on success, preserving full-width integers and floating-point bits. Abstract values, functions and products receive an `expected-scalar` diagnostic. Use the typed API when an expected type is needed to guide inference.

The workbook in `harness/embedding/dependencies.stag` parses the editable expression separately and replaces the price binding's expression tree. A missing name points into the cell snapshot. When a string price makes multiplication invalid, the client checks the independent input declarations separately to display the current price and count. The application chooses this boundary and determines how to display faults in dependent cells.

An instance belongs to one immutable checked program. Create a separate instance for independent state. Retaining any live expression keeps its instance and linked definitions alive.

For a persistent, editable expression, depend on `workspace` and `sink` as well. Create a `Workspace.Cell` on the caller's `Sink.Incr.State.t`. Keep that cell when the source changes and pass new snapshots to `Cell.update`. Observe `Cell.watch` and drive stabilisation from the application. The observation includes the exact snapshot, warnings and one of four states.

- `Invalid errors` reports checking failures for this revision.
- `Pending request` allows the caller to invoke `Cell.evaluate fuel request` outside stabilisation. Editing expires old requests immediately.
- `Evaluated value` and `Failed message` appear after stabilising the evaluation result. Repeated delivery of the same request cannot run the initialiser twice.

Release Sink observers when the view closes and discard obsolete requests. Each request retains the program and graph. Use `Cell.set_scope cell program ["Orders"]` to recheck the original formula against a new module environment. Use `Cell.set_instance cell vm ["Orders"]` to attach multiple cells to the same live module state. Replacing the environment invalidates the cell. Editing a formula leaves the instance intact. A completed cell stores the result of its last evaluation. Changes to guest mutable state do not automatically invalidate other cells.

To follow edits to a shared set of virtual modules, use `Cell.environment state program output` and `Cell.create_in env ["Orders"] (type int) input`. Pass the new source units to `Cell.replace env inputs`. A failed check returns diagnostics and leaves the existing runtime and requests intact. A successful check installs a new instance and expires every following cell's old requests and values immediately. Stabilisation rechecks the observed formulas. A cell attached with `Cell.set_instance` keeps that particular runtime until explicitly rebound.

`Cell.handle` returns a typed handle to an evaluated result. `Cell.read` returns `None` as soon as the revision expires. `Cell.same` compares identities even for different result types. It never reads, compares or casts the underlying values. The salary example in `harness/embedding/salary.stag` keeps input state separate from the replaceable formula scope and computes the two views with Sink.

### Revising a live program

Use `Session.Expression.revise vm checked previous current` to install an already checked program in a new instance. The last two arguments map declaration sites in the old and new revisions to client IDs. Use the same function twice when your identity mapping is unchanged. `Workspace.Cell.revise env checked previous current` performs the same operation and publishes the new instance to following cells on success. It expires their previous requests and results. Fixed cells remain attached to their original instance.

A matching ID nominates a declaration for reuse. The interpreter checks the actual stored literal against both declared scalar types and verifies mutability, initialiser operations and the identity of each dependency. A changed dependency invalidates its transitive dependants. Supported initialisers use literals, scalar references, reads, assignments, sequences and primitive applications. Other initialisers, including closures and user-defined function calls, start pending in the new instance. Requesting them can repeat their effects. Revision itself runs no guest code.

A retained mutable scalar is shared between both instances. The instances share an output callback and reject reentrant execution. A failed or interrupted initialiser may already have changed shared state. Revision reports `Failed_initialiser (path, name)` until its old ID is explicitly retired by including it in the previous mapping and omitting it from the new one. Omitting it from both mappings does not acknowledge a retry. If an internal binding fails and has no client ID, use a fresh instance to reset the entire runtime.

### Tracking declaration dependencies

`Session.Compiler.declarations program identify` builds a value dependency index from the checked program. The callback receives a declaration's owner, nested module path, name and span. Return `Some key` for a client-owned identity or `None` to leave an intermediate binding unlabelled. Macro-generated declarations can receive keys. Shared functor implementations and sealing wrappers stay internal. The implicit `Ord` instance supplies the key ordering. Assign the same key after a rename or line insertion. Reusing a key twice in one revision reports both sites.

`Session.Declarations.find index key` locates the declaration in this revision. `Session.Declarations.affected index edited` returns the edited keys and all their value dependants in checked binding order, following references through unlabelled bindings and cycles. It follows resolved references, so a local name shadowing a global creates no edge to that global.

Use this index to plan updates to views of a successfully checked program. Recheck edits that can change name resolution or types, including new definitions that might repair a failed lookup. The index alone cannot establish that a runtime value or its layout can be reused.

## Benchmarks

Use `_build/stag2_build bench [FILTER ...]` in a Stag project. It selects `let%bench` cases by substring, evaluates each selected argument once and reports the median of five timed batches. The runner initialises targets with selected cases and discards program output during benchmarking. Use `bench --interpreter` to measure the interpreter. See [the comparison harness](harness/bench/README.md) to compare the same workloads across interpreters, generated JS and LLVM.

Stag checks the whole target, then lowers the selected cases and their argument expressions. A filter that matches nothing runs no initialisers. When cases are selected, observable top-level initialisers still run in source order. The cache distinguishes different filter lists.

Parameter labels use the argument's source text with whitespace collapsed and a 40-byte limit, following the Stag 1 compiled convention. Stag 2 validates all labels in each target before filtering, so a duplicate can fail a target even when the filter excludes it. Stag 1 detects parameter collisions while preparing matching groups.

A JavaScript external in a reachable function requires a JS target. The interpreter, JIT and native compiler report `unsupported-external` at its use site before starting the program. An unused function or an excluded benchmark argument can refer to a JS external without imposing that requirement on the selected code.

## LLVM JIT test host

To build just the LLVM worker and C11 runtime, use
`nix develop -c make _build/stag-jit _build/libstag_rt.a _build/stag_rt.bc`.
The development shell also sets `STAG2_RUNTIME_A` and `STAG2_RUNTIME_BC` to
the artefacts from `nix build .#stag-runtime`. The archive includes POSIX
host I/O for standalone executables. ORC supplies those functions when it
loads the bitcode.

```sh
_build/stag-jit --offsets --events events.log --runtime-bitcode _build/stag_rt.bc first.ll second.ll > output.bin
```

Reserve `--runtime-bitcode` for the compiler's trusted runtime. It may call
`exit` for fatal errors. Supply user C modules with `--bitcode`. Batch mode
rejects references to `exit` and `stag_rt_exit` from guest IR and user bitcode.
Use `--exec` for a single program that needs to exit the process.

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

The project driver passes `stag_rt.bc` to the worker for execution and test batches. It discovers local build products or installed assets automatically.

```sh
export STAG2_JIT="$PWD/_build/stag-jit"
_build/stag2_build test --jit
_build/stag2_build exec --jit my_executable
```

Use these commands in a project containing supported Stag 2 sources. The project driver shares each target’s C inputs and runs one JIT process per test file. Each file gets its own globals and the same expectation checks and promotion workflow as interpreted tests. Each JIT test file has its own timeout and 64 MiB output limit. A timeout preserves corrections from other files. The worker limit for `exec --jit` is two minutes. The C11 runtime uses precise pointer maps, a non-moving mark-and-sweep collector and lexical regions. Use it only for trusted code.

The [reference JIT fixture suite](backends/native/jit/README.md) uses Stag 1 to emit IR. It checks both runtime archives and repeats programs in reverse order. Add `--aot` with Clang on PATH to compare against linked executables and time both paths.

## Verification

```sh
make stag2_build
_build/stag2_build build
_build/stag2_build test --js
bootstrap/check.sh
```

`bootstrap/check.sh` runs offline with the initialised submodules, Node, Bash, Python 3, GNU Make and LLVM 21. It checks the self-hosted `stag2_build` fixed point (`Seed -> Gen1 -> Gen2 [-> Gen3]` with `STAG_CACHE=0`), verifies compiler layering, parses the syntax corpus, checks reproducible JS emission, builds all targets, runs the default library and test suites under `--js`, and exercises the project driver, binding macros, stdlib, JS backend and CLI smoke tests.

`bootstrap/check.sh` also exercises the native layout, IR, LLVM and specialisation tests, differential suites and project JIT tests with the C11 runtime. With `STAG_ROOT` optionally set to the pinned Stag 1 checkout in [bootstrap/pins](bootstrap/pins), it additionally compares emitted JS against Stag 1 on the shared fixtures; you can also compare the syntax corpus against Stag 1:

```sh
_build/stag2_build compile --target=js -o _build/corpus.mjs syntax_corpus
node frontend/syntax_test/corpus/compare.mjs "$STAG_ROOT" _build/corpus.mjs
node frontend/syntax_test/corpus/run.mjs _build/corpus.mjs > _build/corpus.json
```

To refresh the checked-in seed after compiler changes, run `bootstrap/update-seed.sh`. It performs a clean fixed-point rebuild (`STAG_CACHE=0`) and verifies byte-for-byte self-reproduction before replacing `bootstrap/seed/stag2_build.mjs`.

## Project discovery

The build driver starts at the nearest `stag-project` and recursively discovers targets, including those in nested projects. Directories starting with `.` or `_` are skipped. To exclude a subtree, add an `ignored_dirs` clause to the root `stag-project`.

```lisp
(ignored_dirs stag-stdlib/native)
```

Each entry names a directory relative to the project root. Use `/` between components and quotes around paths containing spaces. Multiple paths and repeated clauses are allowed. A skipped directory's children are never scanned. The entry above excludes the native library and its executable, which require C externals.

### Platform-specific library modules

A library can supply different implementations of one module behind a shared interface. Use the rebuilt project driver for these declarations.

```lisp
(library
 (name filesystem)
 (select platform
  ((js node) (implementation node/platform.stag)
             (libraries node_support) (js_externals node/filesystem.mjs))
  ((js browser) (implementation browser/platform.stag))
  ((native posix) (implementation posix/platform.stag))
  ((interpreter) (implementation portable/platform.stag))))
```

Put `platform.stagi` beside the library's `stag` file. Each implementation must use the same basename in a subdirectory of that library. A nested target owns its own subtree. Paths cannot cross a target boundary or contain `.` or `..` components. Common source files and dependencies apply to every branch.

Every predicate in a branch must match. Each selected module needs exactly one matching branch. Planning fails if multiple branches match the requested platform, regardless of order. Only matching implementations, dependencies, C inputs and JS externals enter the plan. The project driver checks the selected implementation against the shared interface. Run `build` to check every supported platform of a target with selections in its dependency graph. A target must support at least one platform. A missing branch skips that platform only, while ambiguous selections and other project errors fail the build.

| Command | Matching predicates |
| --- | --- |
| `compile --target=js`, `exec --js`, `test --js` | `js`, `node` |
| `compile --target=browser` | `js`, `browser` |
| `compile --target=native`, `compile --target=llvm`, `exec` (`--native`/`--jit`), `test` (`--native`/`--jit`), `bench` (`--native`/`--jit`) | `native`, `posix` |
| `exec --interpreter`, `test --interpreter`, `bench --interpreter` | `interpreter` |
| `build` | All supported platforms for selected targets and their dependants, otherwise `interpreter` |

The requested output determines selection, even when the compiler itself runs under Node. Whole-project `build` and `bench` plan every target. Benchmark filters select individual benchmarks after planning. An interpreted test run skips `compiled_only` roots before checking their dependencies. Those libraries still participate when needed by a selected root.

### Native C externals

Declare a C function without an attribute, for example `external scale : f64 -> f64 = "scale"`. Only native programs may reach C externals. Add `(c_sources native/scale.c)` and optionally `(c_libraries m)` to a library or its selected branch. Source paths are relative to the library. Both the native linker and JIT use the selected transitive inputs. C sources can include `<stag_ffi.h>`.

| Stag | C |
| --- | --- |
| Sole argument `unit` or result `unit` | No arguments or `void` result |
| `bool`, `char` | `uint8_t` (0 or 1 for booleans) |
| `int` | `int64_t` |
| `i8` through `i64`, `u8` through `u64` | Corresponding fixed-width integer |
| `f32`, `f64` | `float`, `double` |
| `string` | `stag_str_t` |
| Abstract handle | `void *` |
| Argument `ptr[t]` | Pointer to a temporary C value of the corresponding non-void type |

Use `stag_str_data` and `stag_str_len` to read borrowed bytes, including embedded zeros. Create string results and out values with `stag_str_new`. Arguments referring to the same mutable cell with the same C representation and conversion share a temporary. Independent cells stay distinct even when they start with the same immutable record. Different ABI views of a cell use separate temporaries. Stag copies each temporary back once in parameter order. Never retain the borrowed strings, data or slots after returning. C code cannot call Stag closures or raise Stag exceptions.

### Opt-in tests

Use `(manual_tests incr_sweeps)` in `stag-project` to keep a target buildable while excluding it from untargeted test runs. The regular Sink tests still run by default. Run the randomised sweeps explicitly after changes to Sink, incremental scheduling, coroutine frames or runtime behaviour.

```sh
bootstrap/node bootstrap/seed/stag2_build.mjs test --js -j 2 incr_sweeps
```

### Test timeouts

Tests default to five minutes. Set limits in the root `stag-project` with `(test_timeout directory backend duration)`. For example, this project gives Sink's long JS sweeps an hour.

```lisp
(test_timeout sink/sweeps js 60m)
```

The closest ancestor of the target's `stag` directory wins, including that directory itself. Use `.` for the root. At the same directory, `js`, `jit`, `native` or `interpreter` overrides `all`. Duplicate rules for the same directory and backend are errors. Use a positive whole number followed by `ms`, `s` or `m`, up to 2147483647 milliseconds.

JS and interpreter limits apply per test file including setup. The interpreter checks elapsed time cooperatively between instructions, independently of `-fuel`. Each JIT worker’s timeout covers compilation and execution of one test file.

## Updating dependencies

Git records the exact dependency revisions. Check out the desired commit in the corresponding submodule and stage the new revision with `git add sink` or `git add stag-stdlib` before building. For a standard library change, regenerate the embedded sources with `python3 -B bootstrap/update-stdlib.py`. Refresh the seed, run the bootstrap checks and review `git diff --submodule=log` before committing the submodule pointer and any generated changes. See [the standard library notes](bootstrap/stdlib.md).
