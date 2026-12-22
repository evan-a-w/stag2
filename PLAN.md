# Stag 2 rewrite plan

## Recommendation

Build a compiler library in Stag, with a thin CLI and a project driver sharing one Sink graph. Use the existing compiler to build every early milestone. Get one small project through edits, checking, interpretation and JS emission before tackling the whole language. Grow that implementation until it compiles itself, Sink and the standard library. Keep the first compiler available as an independent reference through parity.

There are two separate milestones. Self-hosting means a checkout with Node and its checked-in seed can rebuild a working compiler from Stag sources. Replacement means that compiler also preserves the agreed language, tools, targets and coverage. In particular, JS self-hosting alone says little about native memory safety or staging semantics.

Assumptions for planning

- Keep the source language, project layout, CLI behaviour and native target, including runtime compilation where currently supported. Track deliberate changes separately. Drop the VS Code extension. Deliver LSP and formatting after the compiler, preserving their inputs from the beginning.
- Allow a small host interface for OS operations, JS target support and the existing native runtime/toolchain. Write compiler logic and build policy in Stag. Start with Node as the bootstrap host. A native compiler becomes the normal fast path once verified.
- Keep Sink a separately tested dependency. Pin actual sources including interfaces in the checkout, with an explicit update command and provenance. A bootstrap must work offline without sibling directories.

## Bootstrap baseline

Git pins Sink and the standard library as submodules. [bootstrap/pins](bootstrap/pins) records the optional Stag 1 reference revision. Sink e751897 adds incremental binding macros on the `stag2-macros` branch. The original merged baseline was Stag 355ac33a and Sink 5e700384. The Incr session confirmed the full Sink suite on the interpreter, LLVM and JS. The regression with the sealed Reader and request types is resolved on this pair. Stag 2 is now self-hosted on Node from the checked-in JS seed [bootstrap/seed/stag2_build.mjs](bootstrap/seed/stag2_build.mjs) (refreshed via [bootstrap/update-seed.sh](bootstrap/update-seed.sh)). [bootstrap/check.sh](bootstrap/check.sh) runs offline after submodule initialisation, verifying the self-hosted `stag2_build` fixed point, reproducible probe emission, the default library and test suites under `--js`, macros, stdlib and backends; Stag 1 is now optional and used only for reference comparisons and cross-backend benchmarks.

## Historical evidence and dependencies

Local main was 046786da. The inspected candidate was fix/incr-prereqs at e623ab4a, descending from origin/main 7574b2ed with the JS backend. Sink was 6317738 plus ongoing edits. These are investigation snapshots. Pin a clean pair after the Incr work lands and record the stdlib, runtime, flags and tool versions. Re-run probes there. The old compiler alone has roughly 193k lines in lib/*/src/*.ml. A direct port would retain the hardest coupling.

- lib/js/src/compile.mli accepts the checked Treewalk driver directly. JS need not wait for LLVM. docs/syntax.md describes byte I/O, argv and compile-time restrictions. stdlib/core/dune embeds sources using OCaml today. Ship an ordered source manifest covering prelude, Core, interfaces, Sink, compiler and runtime assets. Read bytes at compiler execution time. Compile-time file reads are forbidden.
- The candidate's lib/js/src/emit.ml uses an eight-byte fallback for unknown layouts. The Incr work is already replacing it with actual JS sizes. Pick that up before pinning. Test budgets against each host's sizes and semantic results across hosts. Never use the compiler host's representation to decide the target's layout.
- JS runtime operations such as dynamic code execution, some reflection and raw memory operations have traps. Audit the transitive *executed* paths of the compiler, including derived code, before relying on them. Guest operations can be represented as data and evaluated explicitly. Keep C calls and native code generation out of the seed's own requirements.
- lib/build/src/{pipeline,program,check_cache}.mli already distinguish interface-only checking, stub hits, partial results and untracked C effects. lib/typecheck/src/{typecheck,prelude_units,compile_time}.mli document shared stamps, mutable prelude state, splice rechecking, output and budgets. These are observable constraints on reuse.
- Use sink/{incr,memo}.stagi and DESIGN.md as the API reference. docs/incr.md describes a proposal. No dependency on Incr_map, SQL, fused code generation or persistent coroutine snapshots.

### Probes on 18/12/2026

Built bin/stag_build/main.exe from e623ab4a in the flake. In an isolated copy of Sink's working sources, stag-build compile --target=js followed by Node printed 1099 for chain, 138 for bind and 804646 for fan, as expected. Compiling chain twice produced identical bytes. These exercise map, map2 and bind. They do not prove arbitrary user-defined nodes work.

**Known regression in the work-in-progress e623ab4a.** The Incr session confirmed the specialisation type-view regression and took the reproducer. Use a16a96c1 for early experiments and verify the eventual fix before pinning. In an empty directory extract only these files from the Sink repository, then use the candidate stag-build binary from that directory.

```sh
git -C "$HOME/dev/sink" archive 6317738 stag-project sink harness/stag harness/util.stag test/stag test/memo.stag | tar -x
stag-build test -js -time-limit 15s incr_test
```

The pinned case fails in sink/runners.stag around Snaps.restart at lines 209–210 and resume. The implicit coroutine's argument and yield types are seen as Sink.Incr.Reader.t and Sink.Incr.req where Sink.Graph.Reader.t and Sink.Graph.Req.t are required. The working Sink copy also failed on the interpreted test path. The binary from the a16a96c1 checkout passed all four pinned tests interpreted with a 90-second per-test limit. This points to the compiler/abstraction boundary, before JS runtime or sizing is involved. Confirm against the eventual merged pair. Reduce to a sealed caller and generic runner, test both accepted and rejected equalities and keep the public abstraction intact. Do not expose Graph internals to make it compile.

The same failure needs no test harness. With just the pinned sink directory and stag-project, put `(executable (name p) (libraries sink))` in p/stag and the following in p/p.stag. Run `stag-build compile --target=js p` then `node p.mjs`. The a16a96c1 binary produced 3. The e623ab4a build failed at typechecking. Use the older binary as a comparison point, not a proposed long-term pin.

```ocaml
module I = Sink.Incr

let main =
  let st = I.State.create () in
  let a = I.Var.create st 1 in
  let wa = I.Var.watch a in
  let sum = I.node st (fun (r : I.Reader.t) =>
    let x = yield_from (I.read wa) r in
    Int.add x 2)
  in
  let o = I.Observer.create sum in
  I.State.stabilize st;
  print_endline (Int.to_string (I.Observer.value_exn o))
```

## Bootstrap contract

1. During development, use pinned Stag 1 and its stag-build compile --target=js to build the single Stag 2 entry point. Keep Stag 2 compiling under Stag 1 until the first fixed point. Inventory syntax, primitives, derives, staging and library dependencies exercised by the compiler itself. Use the full compatible language as needed. Avoid maintaining a second subset compiler.
2. Once complete enough, check in that generated ESM as seed S, a manifest, digest and refresh instructions. Include any required host modules. A minimal launcher runs Node on S with an explicit root and destination. It must work with an empty build directory, offline, without Nix, Dune, an installed Stag or generated project files. The bootstrap command consumes the same project representation as normal builds. Early on, an explicit ordered file list can supply discovery.
3. S compiles current sources into A. A compiles the same inputs into B. B repeats to C. Require B and C to be byte-identical and run the compiler tests and sample projects with both. Investigate any A/B difference on identical inputs. S may be older or emitted by a different compiler. Test in different absolute directories, with varied input enumeration and a clean cache. Use deterministic binder numbering, relative source names, stable traversal, explicit target options and deterministic runtime imports.
4. Everyday builds use the last working Stag 2 to compile changes. Keep the seed out of ordinary diffs. Refresh deliberately from a tested fixed point. For incompatible source changes first ship a compiler accepting both forms, refresh the seed, then migrate sources. Always test the committed seed against HEAD. Retain a reproducible last Stag 1 route for the first transition. A fixed point detects drift, not shared miscompilation.

## Compiler boundaries

[DESIGN.md](DESIGN.md) specifies the proposed library dependencies, module interfaces, ownership rules, staging protocol and extension points.

- Source owns immutable bytes, file identities, line maps, tokens, trivia, recovery nodes and expansion origins. Lower to syntax with stable local anchors. Preserve comments and precise spans. Return diagnostics, partial trees, references and symbol information as data. Keep source mapping separate from semantic identity. Any location observable by reflection or generated code is an explicit input.
- Split shared data into `names` for binder identities and paths, `types` for frozen schemes and signatures, and `typed` for checked expressions and evidence. Resolution owns namespaces, lexical and companion lookup and alias expansion. Elaborate signatures once relative to Self as in compiled_sig.mli. Instantiate, seal, match and print from this representation. Keep declaration identity, abstract type identity and runtime generativity distinct. Use the same structural resolution for module aliases and functors throughout.
- Checking owns local mutable inference arenas for types, rows, modes, regions, implicit evidence and obligations. Finish generalisation, sealing, exhaustiveness, initialisation and coroutine frame checks at the appropriate group boundary. Freeze immutable schemes, typed bodies and evidence at export. Never retain a unification variable or mutable mode cell in a shared result. Import by fresh instantiation. Keep diagnostics on their generating obligations and expansion origins.
- Lower resolved typed bodies to one executable IR shared by the interpreter and both JS and native backends with explicit evaluation order, pattern decisions, control flow, closures, exceptions, suspension points and primitive identities. Validate it independently. Keep type and stage information required for quotes, reflection and specialisation until consumed. Derive backend obligations from one primitive catalogue. Avoid independent analyses of captured values or evaluation order per target.
- Use one interpreter with explicit continuations and a value model covering sharing, mutable places, closures, coroutine frames, exceptions and code. `Session` coordinates the checker and interpreter through explicit typed requests and responses for splices, binding demands, reflection and `Code.run`. Use the same interpreter for normal execution and tests. An explicit stack supports tail calls, limits and cancellation. Test direct execution against emitted JS as soon as functions work. Avoid building a temporary evaluator that becomes a second semantics.
- Preserve JS as a direct high-level target. Port the existing AST/printer, runtime conventions, external imports, integer and byte semantics, tail calls, frame copy/free and persisted values. Keep target runtime support in one versioned source. For native, specialise and lower to a verified layout-aware IR, then LLVM. Reuse existing ABI/runtime support during migration. Test roots, unwind paths, aliasing, region lifetimes, C interoperability and dynamic compilation independently. A JS-hosted compiler emitting native code needs a toolchain bridge. A native compiler needs a native implementation of the host interface.

## Incrementality

### Required for correctness

A completed request must agree with a fresh run at the same inputs, including failures, diagnostics, expansions, output order and generated programs. Recomputing extra work is safe. Reusing a result after one of its inputs changed can be unsound.

Use one Sink.Incr.State per workspace. The host snapshots changes into Vars in batches. Observe the requested roots. Keep observers across watch and editor requests and release them on close. The CLI can use a fresh workspace. Use typed Sink.Memo tables with structural Ord keys. Keys identify questions. Read mutable inputs through the graph. A workspace revision guards publication and never forms part of every key.

**Start with conservative invalidation.** A checking unit reads the full results of its dependencies, including implementations behind .stagi files. Recheck all transitive dependants of a changed unit. Do this even when its interface is byte-identical. An interface controls visibility. It does not establish that a body is irrelevant. No tracking of individual splice reads is required.

| Query | First implementation |
| --- | --- |
| Project and sources | Track directory membership, missing paths, stanzas, overlays, prelude and options. Resolve the visible set before checking. Include possible providers of unqualified names and implicits, even when lookup previously failed. |
| Parse(file) | Read the current bytes. Reparse only changed files, retaining trivia, spans and recovery nodes. |
| Plan(target) | Use declared library dependencies and visible module groups. Include both interface and implementation. Group mutually dependent modules. Widen to the entire visible target closure if dependencies cannot be bounded more tightly. |
| Check(group, context) | Read the group's parses, full dependency results and relevant configuration. Return diagnostics, partial analysis and, on success, a frozen checked group. A dependency failure invalidates prior success. |
| Emit(target, backend) | Read a complete successful program, target settings, runtime assets and ABI. Return bytes or diagnostics. Leave linking, execution and publication to the host. |

Keep programs with shared compile-time initialisation, mutable exports or unresolved cross-unit constraints together wherever splitting would change semantics. Initially use one check of the whole affected program for staging. Select that boundary before executing any effects. If uncertain, widen. Reuse file parsing and independent targets even then. See [the code design](DESIGN.md) for ownership and control flow.

### Safe replay is mandatory at every granularity

- Collect graph inputs before creating a solver or interpreter. Sink may resume a copied coroutine or restart it. Keep its suspended state immutable and copyable. Run local mutation between suspension points and return only immutable products. Never rely on copying a handle to clone its referent.
- Keep language recursion inside the checker. Resolve recursive declarations together, generalise at the language boundary and diagnose illegal staging cycles with their dependency chain. A scheduler cycle cannot implement recursive inference.
- Treat compile-time output as ordered data. Publish once per completed request, including cache hits where output is expected. Preserve shared fuel, initialisation and generativity across a program. Keep live execution and untracked effects outside replayable queries. Never reissue an external call to discover a dependency.
- Cancel superseded work, discard stale results and publish only after stabilisation. Scheduler fuel alone cannot interrupt a synchronous solver step. Measure latency, bound idle memo retention and test repeated cancellation. Use cooperative boundaries between completed groups first.

### Optional optimisations

Interface-only cutoffs, dependency tracking per splice, incremental parsing, declaration-level queries and checkpointed solver state are independent optimisations. None gates self-hosting or replacement. Add one only when measurements justify it and cold comparisons demonstrate equivalence. Keep the conservative path as the reference.

For example, skipping ordinary clients after a body edit requires proving the projected view sufficient for those consumers. Include abstract identities, modes, bounds, aliases, implicit visibility and observable locations. Always verify implementation conformance. A staged client can still read the entire dependency. There is no need to solve precise dynamic dependency tracking to optimise ordinary clients.

### First acceptance test

Build a sealed library A, ordinary client B, transitive client C and unrelated target D. Edit only A's body. Recheck A, B and C, reuse D and unchanged parses, and run the changed executable. Break A's conformance and ensure B and C cannot publish a stale success. Repair it. Add a splice client when staging lands and require its expansion to change too. Exercise missing files, shadowing implicits, a cycle and its repair, comment-only edits, cancellation and undo. Compare every completed result with a fresh workspace. Measure work separately from behaviour so a future sound optimisation can change the expected counts.

## Project driver and tests

Implement stag-build as a client of the same workspace API. Start with stag-project, library and executable stanzas, dependency ordering, .stag/.stagi pairing, wrapping and sealing, prelude selection, check, compile to JS, test and explicit promotion. Add discovery, generated interface corrections, execution, native linking, benchmarks, external policies and formatting as their consumers arrive. Test missing and duplicate modules, cycles and standalone files. Keep path discovery, process control, atomic replacement, directory creation and watches in a narrow host layer. Implement missing OS calls as target bindings. Bootstrap should need only explicit inputs and byte I/O.

Keep an in-memory graph first. Persist only versioned immutable artefacts with complete input and tool identities. Check negative lookups and external dependencies on reuse. Publish atomically after success. Test corrupted and incompatible caches with clean fallback. No persistence of interpreter heaps with host resources or scheduler state.

### Equal coverage is a release condition

The candidate contains about 3,678 OCaml test declaration matches, 61 cram files, 26 top-level Stag test files with 229 declaration matches, paired interfaces and six benchmark programs. These are inventory hints. Text searches count embedded examples and miss generated cases. lib/driver/test/test_mode_fuzz.ml alone exercises 1,100 trials. Include module_type_cases, executable docs, platform-specific tests, runtime harnesses and the external Sink suite.

1. Export actual cases and configurations from the pinned baseline. At each release gate require zero unaccounted or deferred cases in its scope. Track formatter and LSP cases until their later gate. Agree any exclusions beyond VS Code explicitly. Track origin, behaviour, fixtures, options, expected diagnostics with spans, output bytes, exit status, host/target and replacement test. Archive generated inputs as well as seeds. Require a disposition for every case, including known failures, deferred tooling and explicit exclusions. Retire implementation-specific tests only after covering their invariant or documenting why it ceased to exist.
2. Run shared source fixtures against both compilers. Keep readable expect tests, including failures. Compare types, scopes and interfaces structurally up to legitimate renaming. Compare rendered output separately for user-facing contracts. Investigate disagreements against the language spec and regressions. Keep fixed compiler bugs as positive or negative examples.
3. Replace the second interpreter's testing role with independent properties, reference models, old-compiler results and interpreter/JS/native differential execution on supported intersections. Retain backend-only cases. Cover phase order, aliasing, persistent lifts, generated exceptions, GC stress, region escape, frame copy/free, tail calls, ABI, FFI, resource limits and crashes. Preserve both runtime variants where shipped. See lib/{runtime_eval,llvm}/test/test_*differential.ml.
4. Run edit sequences against fresh checks and builds, including failed and cancelled ones. Exercise Sink replay and invariants. Check semantic results and recomputation bounds separately. Maintain independent oracle cases for resolution, inference and evaluation since backends share lowering.
5. For speed, time clean and warm runs and one-test turnaround on identical cases. Record CPU, wall time, peak memory, compiles, links, process starts and query counts. Share frozen prelude and checked fixtures, batch compatible snippets, select by case and cache identical artefacts. Keep mutable execution state isolated. Use a persistent LLVM ORC JIT worker for most native execution tests. Keep separate processes for CLI, process failure, timeout, runtime code generation, ABI, linker and executable tests. Shuffle order and compare cold runs. Keep full forced coverage in CI. No performance gain is assumed.
6. Preserve at least every benchmark from the pinned suite, including individual parameter choices and the calls workload. Keep a backend matrix for both reference interpreters, generated JS on Node, the new interpreter, LLVM JIT and ahead-of-time LLVM. Verify results before timing. Report unsupported cases individually. Separate cold start, compilation, linking and steady-state execution. Measure the warm edit-to-one-test loop before migration.

Open code still needs a generated-interface round trip for inferred context and presence joins. The checker preserves joins in schemes, but the interface printer cannot yet express the corresponding `where` constraints on rows, presence, conditional payload equality and assignment. Include disjoint contexts, shared labels and omitted substitutions in the comparison against Stag 1. Overlapping optional payloads currently unify eagerly even when later specialisation removes one occurrence.

First-class modules currently use named flat package contracts, including aliases and nullary abstract type equations. Extend package identity to structural contracts before accepting independently declared equivalent signatures, nested modules or anonymous signatures. Compare generated interfaces against the pinned expanded signature form and recheck them after printing. Keep separate tests for forward signature references, fresh existential binders on each unpack, read-only access through slots and shared mutable exports.

## Planned refactors

These take priority over new parity features but come after open bug fixes. Paths are given relative to the library directories. Commit each refactor separately and run the full verification after each.

### Before mutually recursive files

- **Typed emission.** `backends/js/emit.stag` and `backends/native_emit/emit.stag` build output by string concatenation, and `backends/native_emit/heap.stag` contains raw LLVM IR text. Emit a `Js_ast` and a `Low_ir`/LLVM IR AST as sketched in [DESIGN.md](DESIGN.md), so only a printer produces text. Keep output byte-identical where practical and verify with the JS, JIT and differential tests.
- **Split `Scope.t`.** `frontend/check/scope.stag` holds about 45 fields mixing immutable lexical scope, mutable checker services and caches, stage and replay context, feature flags and about ten recursion-breaking callbacks. Split it into separate sub-records for the lexical environment, checker services, stage and replay context and options. Keep the callback fields isolated so they can be deleted once files may be mutually recursive.
- **Split monoliths that do not need cross-file recursion,** such as `frontend/mode/graph.stag` and the separable parts of `frontend/check/scope.stag`.

### Compiler structure after mutually recursive files

Stag 2 groups mutually recursive files within a library in `frontend/session/order.stag` and checks each group with a shared solver. Library-level cycles remain errors. The self-hosted seed supports these groups.

- **Checking.** `Infer` checks expressions, `Infer_pattern` checks patterns, and `Infer_binding` checks functions and generalises bindings. Staging, coroutines, quotation and local modules call these modules directly. `Scope`, `Annotation`, `Type_elaboration`, `Correspondence` and `Applications` also use direct calls for static dependencies. The splice evaluator passed to `Check.Checker.check_with` remains an explicit boundary between the checker and interpreter libraries.
- **Reflection.** `Reflect` and `Syntax_declaration` decode mutually recursive expressions and declarations. Nested modules share the enclosing expression's splice accumulator.
- **Parsing.** `Syntax.Parser` provides the file and path entry points. `Parse_expression`, `Parse_pattern`, `Parse_type` and `Parse_declaration` share `Parse_items` and an abstract `Parse_cursor`. `Parse_recovery` locates declaration boundaries after errors. Lookahead commits its token position and recovery state together.

## Active compiler queue

Rag and Vision supply use cases and acceptance criteria. Keep implementation in Stag 2, its tools and the necessary standard library APIs. Use self-contained compiler fixtures for both consumers. Leave application changes, formula rewrites, browser services, scheduling, RPC and the GPU translator to their own projects.

1. **Reduce call and allocation overhead.** Build on the merged typed IR and packaged LLVM tools. Complete the focused optimisations below before numeric types.
2. **Numeric types next.** Start before the broad optimisation work. Implement the first end-to-end group of `f32`, `f64`, `i32` and `u32`, followed by `i8`, `u8`, `i16`, `u16`, `i64` and `u64`. Preserve existing signed 64-bit `int` behaviour. Decide the `i64` relationship, literal defaults, conversion and overflow rules before freezing the API. Prefer explicit conversions between widths. Keep general operator syntax independent.
3. **Compiler support for macros.** Implement fresh binders, located diagnostics and typed quote inspection as described below. These enable safer syntax DSLs as well as future typed kernel compilation.
4. **Target and dependency handling.** Select roots before lowering tests and benchmarks. Reject reachable unsupported externals at their source locations. Support pinned cross-project libraries, local overrides and JS assets. Expose typed native imports and exports, object files and link dependencies. Use numeric layouts to validate ABI boundaries.
5. **Browser and embedding support.** Complete the browser and persistent-session contracts below. The browser host and compiler libraries already exist. Test the public entry points from a clean consumer.
6. **Optimisation and native runtime.** Continue type, layout and mode preservation, specialise generic code and implicit dictionaries, extend direct calls and tail calls to more cases, inline and remove dead code. Lower to native IR for unboxed data, local and region allocation, GC and ABI work. Track performance and semantic parity separately.
7. **Infix and prefix operators.** Implement parsing, elaboration and execution before the LSP and formatter. Test precedence, associativity, overload resolution and short-circuit evaluation on all three backends.
8. **LSP and formatter.** Use the shared compiler graph for editor diagnostics and references. Verify formatting preserves operator grouping and round-trips through the parser.

### Platform-selected libraries and foreign calls

Resolve platform-specific library modules from build declarations. Require one shared interface and exactly one matching implementation per selected module. Select dependencies before checking the graph. Keep macro execution on the build host separate from the output platform when cross-compiling. Check both dependency graphs and include their inputs in cache keys.

Implement filesystem, process, environment, clock and digest services in ordinary libraries. Provide JS and native bindings through generic external calls. Keep host capabilities explicit for interpreted programs, tests and compile-time evaluation. Decide the C calling convention, memory ownership and error propagation before implementing native bindings. Share the binding contract between JIT and linked programs.

### Native compiler and build driver

Work towards native executables for both daily commands in parallel with the focused optimisations and numeric work. Keep the JS seed for bootstrapping. Define one host interface with Node and native implementations. Supply native arguments, byte and file I/O, filesystem discovery, atomic writes, clocks, digests and process control. Share the LLVM worker and linker protocols. Require Node only for the JS bootstrap and operations that execute JS.

Bootstrap native tools from the seed, rebuild with those tools and compare generated artefacts, diagnostics and cache behaviour. Run both installed CLIs in an isolated environment with no Node executable accessible, including via absolute paths. Verify checking, JS generation, native compilation and linking, and JIT execution. Test JS execution separately. Measure cold and warm compiler time and peak memory, and stress collection and deep recursion before switching defaults.

### Focused optimisations before numeric types

1. Recognise fully applied calls to known functions in shared IR when intermediate applications only create closures. Pass arguments directly and turn saturated self tail calls into loops with simultaneous parameter updates. Preserve each captured binding that can survive the loop back edge with a fresh per-iteration binding, or retain the original call. Test a closure passed as an accumulator and invoked after parameter reassignment. Keep curried entry points for escaping functions and preserve partial and excess application, evaluation order, captures and exception boundaries.
2. In JS, omit `$run` at direct calls proven to return ordinary values. Analyse transitive returns across recursive groups using resolved IR function identities and call edges. Preserve the trampoline for unknown and potentially bouncing calls and maintain stack safety for mutual tail recursion.
3. Forward fields of immutable tuples constructed only for immediate destructuring. Remove unused temporaries when safe. Preserve evaluation of effects, traps and initialisers even when their results are unused.

Compare generated code and repeated warmed runs of `count_char`, `sort` and `fib` against the same inputs before each change. Check output digests and measure call and allocation changes separately from elapsed time. Test deep recursion, argument swapping, closures retained from successive iterations, forwarding to mutually recursive tail calls, side effects, exceptions and escaping partial applications across compile-time evaluation, the interpreter, JS and LLVM. Keep signed 64-bit `int` semantics intact.

### Numeric acceptance criteria

Cover literals and range diagnostics, arithmetic, comparison, explicit conversions, bitcasts, size and alignment, pointer-free classification, array and buffer storage, reflection, staging and persisted code. Exercise the same cases in the interpreter, compile-time evaluation, JS and LLVM JIT/AOT. Include signed and unsigned boundaries, overflow, division and shifts, binary32 rounding, infinities, signed zero and NaNs. Separate arithmetic NaN behaviour from bit-preserving storage and bitcasts. Avoid accidental JS precision loss, double rounding and LLVM fast-math assumptions. Verify clean seed reproduction. Treat half-precision storage and arithmetic as follow-up design decisions.

### Macro and reflection contracts

- **Hygiene.** Use opaque fresh identities for generated bindings and their uses. Keep hints separate from identity. Cover nested quotes, replay, repeated expansion, shadowing and user names such as `__rag_state`. Preserve intended public names and resolved references.
- **Diagnostics.** Expose opaque snapshot-relative spans, a synthetic fallback and structured errors and warnings with related locations. Exercise a rejected DSL subexpression and duplicate bindings. Check warning replay and span remapping after edits.
- **Typed inspection.** Add a read-only sibling to `Stag.Code.erase` over elaborated expressions. Retain expression and pattern types, binding schemes, resolved calls and evidence, including syntax-only quotes. Preserve seals and generic cases without exposing solver cells. Exercise a numeric expression, projection and explicitly supplied quoted helper in a compiler fixture.

Compare clean, incremental and disk-cache results. Remap frozen identities, preserve sharing and invalidate consumers of inspected bodies, evidence, declarations and source snapshots. Cover body-only edits behind unchanged interfaces, unrelated edits, reordered recursive files and sealed data. Version changed persistence formats.

### Consumer acceptance criteria

- **Rag and notebooks.** Provide a Stag library for persistent sessions. Test it from a Stag consumer, including when compiled for a browser. Support in-memory modules, expression fragments in lexical scope, recoverable diagnostics, syntax transformation and serialisation, bounded execution, explicit host capabilities and value inspection. Support JIT-first execution and interpretation while compilation proceeds. Keep checked declarations, runtime identities and invalidation independent of execution tier. Installing compiled code must preserve live values and never replay initialisers. Discard obsolete compilation results after edits. Keep the interpreter available when compilation fails or the host restricts runtime code generation.
  - Track declarations independently of source offsets. Accept caller-supplied identities across edits and renames. Preserve lexical order and recursive checking groups. Track failed name lookups so introducing a definition can repair an expression without editing it.
  - Compose checking, diagnostics and evaluation validity with the caller's Sink graph. Keep runtime evaluation explicit. Checking and observing diagnostics must never run runtime initialisers. Preserve unaffected identities and mutable cells across edits and failed checks. Invalidate edited definitions and dependants without replaying host calls. This requires no effect system.
  - Use `Stag.Type.t['a]` to check the expected type before evaluation. Preserve nominal identity and reject stale results. When comparing witnesses for different types, keep values in their own typed storage until equality and representation compatibility are established. Use a uniform indirect representation for heterogeneous storage.
  - Consider modular implicits for type-specific operations that callers would otherwise pass repeatedly, following the prelude's `Copy` and `Free` APIs. Verify inference at real call sites, including abstract types and missing or ambiguous instances. Keep type identity, layout compatibility and lifetime checks independent of instance selection.
  - Reuse the compiler's existing layout plans and polymorphic layout dictionaries. Direct value sharing requires compatible target representations, including alignment, field offsets, tags, pointer tracing and calling convention where applicable. Size alone cannot establish compatibility. Across representations use verified conversion for values that can be copied, or a typed, lifetime-safe handle for identity-bearing values. Indirection alone never authorises a cast. Preserve aliasing, mutability, ownership and region constraints. Reject unsupported transfers.
  - Test equal-size distinct types, mixed-width records with padding, variant encodings, polymorphic layouts, incompatible interpreter and compiled representations, shared mutable aliases, expired handles and edits between checking and evaluation.
  - Exercise the salary scenario in a self-contained fixture. Start with 12 × 3, update the count to 4, replace the price with unresolved `salary`, then insert `let salary = 7`. Check both consumers recover to 28 and the count retains its handle and value across the error and shifted offsets. An unrelated host counter runs once on explicit evaluation, stays unchanged through checks, failures and repairs, and remains pending after its own edit until requested.
- **Interpreter and compiled interoperability.** Align interpreted values with the compiled representation for each target. Keep the public typed session API independent of the interpreter's internal value constructors. Support compiled Stag calling interpreted code which calls back into compiled Stag, with the same mutable objects and closure identities throughout. Preserve the target's indirect call and tail-call conventions, rooting across allocation, region and code lifetimes, and exception propagation. Exercise nested callbacks, partial applications, GC during re-entry, stale code after edits and cross-boundary tail recursion. Keep code and its environment alive while closures refer to them. Measure boundary costs and reuse of JIT-compiled definitions against interpreted execution before claiming a speedup. Sharing raw values requires a common runtime and address space.
  - Carry forward the asynchronous design in Stag 1's `docs/runtime_compile.md`. Submit immutable checked code to a background compiler thread or helper. Execution can start in the interpreter without waiting for optimised code. Retain live captures in the executing runtime. Share compiled code between compatible instances independently of their captures. Never transfer guest heap pointers to an isolated worker.
  - Give already-returned functions stable callable identities. Publish compatible code at call boundaries so active calls finish on their original implementation. Verify nested and concurrent calls, failure, cancellation and late completion after edits. Expose non-blocking status and explicit waiting for callers requiring compilation. Switching a Sink computation at a stabilisation boundary must not invalidate its values or trigger user effects. Test with deterministic completion ordering before measuring latency.
- **Vision.** Expose browser ESM through the build tools using the existing selectable JS host. Load modules without Node globals or redirects. Test exports, source maps, explicit UTF-8 and checked JS number conversion, translated exceptions and callback identity across registration and removal. Exercise target-specific dependency and linking rules with small fixtures.

## Delivery order and gates

| Step | Deliverable | Evidence required before advancing |
| --- | --- | --- |
| 0 | Pin compiler, Sink, host contract and compatibility inventory | Memo, copyable custom node, cancellation and JS size probes pass. Node reads project files, emits another runnable module and reports errors. Capture baseline cases in parallel. |
| 1 | Source layer, minimal project reader and typed query layer | Two-module project and edits. Parse recovery, missing imports, stable diagnostics, deletion and clean comparison. Run under Stag 1 and its generated JS. |
| 2 | Small end-to-end compiler | Functions, data, matching, signatures and errors. Run the same program through the single interpreter and JS. Demonstrate conservative transitive rechecking, unrelated target reuse and conformance failure. |
| 3 | Language and build closure | Extend in tested slices through modules, modes, implicits, coroutines, staging, reflection and persistence. Include interfaces and negative cases in every slice. Compile Core, Sink and compiler packages progressively. Pass the staged edit example. |
| 4 | Self-hosting | Node-only clean rebuild, fixed point, reproducible seed refresh, compiler runs its own tests, compares with Stag 1. Switch daily development here. |
| 5 | Replacement | Native/runtime and remaining build parity, full compatibility matrix and performance report. Start native ABI experiments earlier once typed lowering is stable. Add LSP and formatter on the shared graph after the initial compiler. Verify partial programs, references, formatting idempotence and round trips before closing tooling coverage. |

Review first the boundaries around frozen identities, effects and evaluation order, cancellation and the seed's dependency closure. The highest risk is reusing a result whose hidden inputs changed. File organisation, CLI wrappers and mechanical fixture conversion deserve less review once exercised by the differential suite.
