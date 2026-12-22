# Stag 2 code design

Proposed implementation for the [rewrite plan](PLAN.md). The names below describe Stag libraries, files and contracts. Examples are interface sketches, not compiled sources. Start with the files needed by the first example. Create separate libraries at dependency boundaries, not one library per type.

## Macros in compiler sources

Use macros when one declaration can replace several tables or a binding can express repeated control flow. For example, Mode.Axis derives exhaustive matches from one ordered list of chains. Macros.Bind propagates failures from option and result bindings. Sink.Let_syntax builds incremental nodes directly, preserving dependency order and avoiding intermediate tuple nodes.

Keep caller expressions intact, evaluate inputs once, and anchor generated references in the defining module. Reject unsupported annotations explicitly. Test expansions under shadowing and exercise the generated code on each backend. Change Sink macros upstream and refresh the pinned tree together with their callers.

## Dependency direction

Each row lists direct compiler dependencies. Every library may use Core. Keep public types and operations in .stagi files. Use explicit library signatures to hide internal modules. Applications assemble the libraries. Compiler libraries never import an application.

| Library | Depends on | Owns |
| --- | --- | --- |
| source | — | File_id, Snapshot, Span, Origin, Diagnostic |
| names | source | Symbol, Binder, Path, Identity |
| syntax | source, names | Token, Lexer, Parser, Tree, Surface, Desugar |
| project | source | Stanza, Manifest, Target, Plan |
| types | source, names | Scheme, Signature, Mode, Primitive |
| typed | source, names, syntax, types | Expr, Pattern, Evidence, Code, Body |
| check | source, names, syntax, types, typed | Scope, Resolve, Infer, Modes, Implicit, Seal, Group, Freeze, Checker |
| executable | source, names, types, typed | Fragment, Lower, Capture, Verify |
| interpreter | source, names, types, typed, executable | Value, Heap, Frame, Interpreter |
| session | source, names, syntax, types, typed, check, executable, interpreter | Demand, Initialisation, Session, Checked_program |
| js | source, names, types, executable | Js_ast, Runtime, Emit, Print |
| native | source, names, types, executable | Specialise, Layout, Low_ir, Verify, Llvm |
| workspace | source, syntax, project, names, types, session, executable, Sink | Inputs, Queries, Workspace |
| app | project, source, workspace, session, executable, js, native | Host, Actions, Commands, CLI entry points |

Names defines identities and path structure without resolving them. Types defines frozen schemes and signatures without embedding expression bodies. Typed attaches evidence and types to expressions and represents quoted code. Keep mutable inference cells in check. Backends receive verified executable IR and the type information it retains. They never lower the typed tree again.

Only workspace imports Sink. Supply each emitter to the workspace as a pure function accepting a verified program and explicit settings, returning bytes or diagnostics. Wire only supported targets into each executable. The JS bootstrap should not link a native toolchain just to select the JS emitter. Later the LSP consumes workspace snapshots, while the formatter consumes syntax and source. Share semantic analysis with the LSP through immutable views.

Use the first vertical slice to check this layering. Enforce allowed dependencies in stag-build tests, including a check for transitive imports of Sink or host bindings by the checker. The language prelude exposes effects, so imports alone cannot ensure purity. Run compiler library tests with forbidden host operations trapped and exercise replay.

## Data crossing each boundary

| Product | Producer and contract |
| --- | --- |
| Parsed | Parser returns a lossless token stream with trivia and a recoverable tree. Missing nodes are explicit. Desugar produces the surface language used by checking and macro input, with origins. |
| Analysis | Checker returns diagnostics, symbols, references and available types on success or failure. Consumers can inspect damaged input without manufacturing a successful program. |
| Checked_group | Freeze constructs this abstract value only for a closed, solved group. It contains frozen schemes, public signatures, typed bodies, resolved operations and dependencies. Imports expose only the sealed view to resolution. |
| Checked_program | Session closes all groups, validates interfaces and initialisation and resolves deferred obligations. No error placeholders. The assembly path consumes only successes. |
| Verified | Executable.Verify is the sole constructor. Check binding scope, argument counts, control transfers, capture slots, primitive arguments and frame transitions. Verify staged fragments against their explicit import context too. |
| Artefact | A target returns bytes, declared auxiliary files and structured diagnostics. Only Actions writes files or starts processes. |

Use abstract constructors to enforce transitions. A failure carries partial analysis but no executable handle. Keep warnings as structured diagnostics with stable categories, severity, primary and related spans, and origin chains. Apply presentation policy at the edge. Never identify a declaration, error or splice by its display text or source position.

### Proposed public interfaces

These sketches show the direction of calls. Each section belongs in the named file's .stagi. Keep raw inference and execution state out of the interface to Workspace.

```ocaml
(* frontend/session/session.stagi *)
type outcome = Complete of Checked_program.t | Invalid
type report = {analysis : Analysis.t; output : Output.t; result : outcome}

val check : Inputs.t -> report
val run : Runtime_host.t -> Inputs.t -> Run_report.t
val build_with_effects : Compile_host.t -> Inputs.t -> report
```

Inputs here is the compiler's immutable bundle of ordered parsed groups, available frozen dependencies, prelude and settings. Session does not know project files or how the workspace obtained the bundle. Checked_program is the closed result for the selected root, which may be a library. Its exported groups are available for further checks. Keep Analysis, report and the input constructors accessible through Session's library interface. Reject an attempted standalone check of an open group before publishing any frozen product.

```ocaml
(* build_system/workspace/workspace.stagi *)
type t
type subscription['a]
type progress = Paused | Stable
type observation['a] = Pending | Current of Revision.t * 'a | Closed

val create : Backends.t -> t
val apply : t -> Batch.t -> Revision.t
val analyse : t -> Target.t -> subscription[Session.report]
val prepare : t -> Target.t -> subscription[Preparation.t]
val build : t -> Build_request.t -> subscription[Build_result.t]
val advance : t -> int -> progress
val observe : subscription['a] -> observation['a]
val close : subscription['a] -> unit
```

Preparation is either a valid Session.Inputs bundle or project diagnostics. A subscription owns its workspace reference. Closing is idempotent. Pending includes the interval between applying edits and finishing stabilisation. The observation revision belongs to the completed workspace batch, even if the underlying value was reused. Treat malformed projects and missing targets as reported input errors, never as permanent Pending. Reserve graph invariant failures for internal errors.

Define the target-neutral Artefact and emission request in executable. Backends is an immutable registry built once per workspace, keyed by the target variant. Each entry provides target facts and a function from those settings and Verified to an emission result. The same registry serves both the cached build path and a live build after effectful checking. No emitter gets access to the workspace.

### Identity and representation

- A file key is a project-relative path with an explicit project root. A span references an immutable source snapshot and byte interval. Map to terminal columns and LSP positions at presentation time. Expansions retain both call-site and definition origins.
- Use distinct abstract types for binders, declarations, abstract types, runtime objects and IR blocks. A declaration is scoped by a structured compilation unit identity and local binder. Keep references bound to their owning frozen unit. On replacement invalidate all users. No need to match anonymous binders across edits. Reject assembling two versions of the same unit.
- Resolve lexical names once into structured paths. Keep the path as seen through a seal distinct from its defining identity. Signature items refer to a relative Self root. Instantiate by a typed substitution preserving shared identities. Scope lookup, implicit search, matching, reflection and printing use that representation. A printer never feeds the equality algorithm.
- Keep inference cells and frozen types separate. Freeze translates an entire group with one correspondence table so recursive types, sharing and quantified variables survive. Instantiate quantified variables freshly per use while retaining nominal identities. Never freeze a partially solved cell as a universally quantified variable. If a variable is intentionally shared and monomorphic, enlarge the checking group.
- Stable serialisation assigns deterministic local numbers by traversal. Do not serialise graph ids, heap addresses or allocation order across requests. Give code and persistent data explicit, versioned encodings and validate imported references and layouts.

## Checker internals

Keep the solver local to one checking transaction. Its mutable state includes type and mode variables, pending constraints, speculative decisions and fresh names. Persistent scopes describe what is in view. A child scope is an extension of a parent, so leaving a module or failed candidate cannot leak bindings.

1. Group collects declarations and computes legal recursive components. Introduce placeholders for exactly the names allowed by the language. Dependency analysis covers signatures, generated declarations and the prelude. Within a component use one solver until generalisation.
2. Resolve performs path and alias lookup with explicit namespace, stage and viewpoint. It returns a resolved entity or structured failure. Keep visibility checks here. Seal controls the view exported from a module. Retain hidden implementation evidence only for consumers authorised by that view.
3. Infer checks expressions against expected types or synthesises a type. Patterns, applications and declarations have separate modules. Modes, effects on places, escape checks and coroutine obligations attach to the same typed expression. Return explicit coercions and implicit evidence. Lowering never searches for an instance again.
4. Implicit explores candidates in isolated solver branches. Start with persistent state or a complete private copy for trials. Commit one successful branch only after ambiguity checks. A failed branch discards constraints, generated evidence and diagnostics. Do not run external effects speculatively. Add a rollback trail only if profiles justify it.
5. Finish checks pending obligations at their defined scope, including initialisation, exhaustiveness, layout and frame Copy/Free. Generalise only where allowed. Verify implementations against interfaces, freeze the public and executable products together, and retain diagnostics separately.

Avoid a global environment record passed through every function. Give each subsystem an abstract API. For example, the resolver needs a scope and a path, the unifier needs solver-owned types and an origin, and the signature matcher needs two views plus a fresh substitution. Recursive syntax dispatch stays in Checker. Helper modules receive narrow operations or return obligations instead of importing Checker back.

## Checking and execution without a package cycle

Check and Interpreter are peers. Session drives both with an explicit stack of pending requests. Use ordinary calls within each library. Every crossing goes through a typed request and response handled by Session. These are local control transfers within one request, independent of Sink checkpoints. A private frame remembers what response is expected. Use separate resume operations for different response types. Never cast an untyped result or install global callbacks.

| Request | Session action | Response |
| --- | --- | --- |
| Checker needs a splice | Lower and verify the checked fragment in its current view, initialise the required bindings and run it | Syntax, a type, declarations or an opaque session-local value, according to the splice kind |
| Interpreter needs a binding | Ask Checker to complete the owning group if necessary, then consult the initialisation table | The existing binding or its first evaluation |
| Interpreter needs reflection | Resolve the declaration in the supplied sealed view and stage | Its permitted reflected description |
| Interpreter encounters Code.run | Freshen the quote's binders, recheck at the requested type, level and viewpoint, lower and verify | An executable fragment with explicit capture slots |

Checker can carry a type parameter for opaque evaluator handles, instantiated by Session with the interpreter's handle type. Never put a live handle into a frozen type or typed body. Convert persistent values to a graph preserving sharing and cycles. Unsupported escapes need a located error or a live request where the operation permits it.

Session owns a fresh name supply, phase budgets, demand stack and initialisation state. Track checking status separately from value initialisation. A recursive function can refer to its declaration before its value is demanded. Forcing a binding already being initialised needs the language's recursion rule and a diagnostic chain for illegal cycles. Cache successful initialisations by binding instance within this execution. Preserve identity of exceptions and shared mutable values. Keep mutable or ungeneralised prelude units and their dependants session-local. Charge each evaluation once under its phase's budget.

**Example.** A splice asks for a later definition whose body contains another splice. Session suspends the first demand, completes the later group, executes its splice and resumes the waiting check. Before executing a splice, commit its lexical scope, resolved inputs and typing prefix. Record its expansion once per structural occurrence and instantiation in the live session. This is separate from binding initialisation. If generated declarations change a recursive group, recompute only pure analysis and consume that same expansion, preserving fresh identities, output and charges. An expansion cannot retroactively supply its own prerequisites. Apply the language's staging cycle rules before committing any speculative effects. Never replay a live VM to undo type inference. Validate generated syntax again in its insertion scope.

### Three entry points with one implementation

| Entry | Lifetime and effects |
| --- | --- |
| Session.check | Pure given an immutable input bundle. May run the interpreter for deterministic staging. Returns frozen products and an ordered output log. No OS capability. |
| Session.run | A live request drives the same checker and interpreter through staging and runtime when state must carry across. Keep their heap alive. Do not replay an earlier check log as well. A wholly unstaged program can execute directly from a verified product. |
| Session.build_with_effects | Explicitly authorised compile-time externals require a single live request. Take the full input bundle before execution, enforce per-library capabilities, and continue from the current interpreter after a call. Bypass cached checking and emission for that request. |

Choose the path from the command and declared capabilities before observing a check. A live path observes inputs, not a check that it would have to repeat. For interpreted tests match the baseline's setup and per-test state boundaries. Keep interpreter instructions common to all paths. Only the capabilities and lifetime differ. A speculative editor request reports unavailable external evaluation without invoking it. An explicit run or build cannot claim success from such a partial result.

## Incremental implementation

### Workspace surface

The application calls Workspace.create, applies a batch of input changes, subscribes to a typed request, advances with a fuel budget, reads a completed result and closes the subscription. Hide Sink handles. Expose separate operations for analysis, build and live input preparation. A request for analysis cannot accidentally link or execute a program.

| File | Key operations and ownership |
| --- | --- |
| inputs.stag | Apply a batch of creations, replacements, removals and overlay changes. Maintain a watched membership input and per-file presence and bytes. Removing an overlay restores the underlying snapshot. |
| queries.stag | Construct typed memo tables in dependency order. Each table closes over only its prerequisites. Use a structural key per table. Make query results immutable by interface, including any arrays behind them. |
| workspace.stag | Own State, subscriptions and publication revisions. Cancel an obsolete stabilisation before applying its successor. Disallow released observers. Never publish a partial result from a cancelled revision. |
| actions.stag in app | Discover files, feed Inputs, render results and materialise successful artefacts. Capture the revision of each request and reject obsolete writes. Explicit promotion is a separate user action. |

Example data flow for checking a non-staged group, in pseudocode.

```text
check(group_key, reader)
    group   = read(group_plan(group_key), reader)
    sources = read_all(group.files.map(parse), reader)
    imports = read_all(group.dependencies.map(check_handle), reader)
    config  = read(settings_for(group_key.context), reader)
    return Session.check(group, sources, imports, config)
```

Project.Plan describes the declared library graph and visible file sets. Workspace combines it with Syntax dependency summaries and the checker's language grouping rules exposed through Session. Plan the acyclic group graph before checking. Each memo body reads its current group projection and obtains current dependency handles through Sink.Memo.get inside that computation. Never close over the first plan's handles. Construct the memo family once per workspace, with recursive access through a lookup function fixed at construction. A group key carries its membership and context, not source versions. Use per-group plan projections so changes to unrelated targets do not invalidate the whole workspace. Missing groups yield a structured invalidation. Do not let a public-signature projection hide body changes. Use a full dependency edge even for a sealed import. Keep the same checking API for a whole staged closure. There it receives all sources and no cached live imports.

Read through Incr.read or read_with. A borrowed value from read_with cannot survive a suspension. Use immutable, cheaply copyable references for large frozen products. Do not carry a mutable accumulator through a copied frame. Bind yields separately and check the frame's Copy evidence under the pinned compiler. A completed query returning the same public signature still propagates implementation changes. Avoid semantic equality cutoffs in the first implementation.

For every input setting name the consumer. Parsing depends on source bytes and language options. Checking also depends on the prelude, limits, stage permissions and any layout facts it observes. Emission depends on target options and runtime assets. An optimisation level change should not reparse sources. Changing a target layout used by a splice must recheck it. The graph is the source of invalidation. Do not maintain a parallel dirty-bit scheme.

## Lowering and extension points

Lower typed expressions to functions with explicit blocks, parameters, ordered operations and terminators. Keep source origins through transformations. Use structured operands for typed constants, locals, places and closures. Represent joins by block arguments. Distinguish ordinary calls, tail calls, throws, yields and returns. Compute capture sets and suspension liveness once. Preserve type witnesses and stage information until each target consumes them. Lower a checked fragment and a complete program through the same code.

Interpreter uses explicit call and handler frames over that representation. JS may recover structured control flow or use a dispatch loop for irreducible blocks. Keep its existing runtime conventions and JS AST printer approach. Native specialises the same high-level program, computes layout and roots, then verifies low-level operations before LLVM emission. A single target description supplies layout facts to checking and emission. JS host object size and native guest ABI size answer different questions.

### Native execution for tests

Feed the same verified LLVM modules to either the ahead-of-time driver or a batch JIT host. Use LLVM ORC for ordinary terminating cases. Keep a worker for a batch, give each program its own symbol namespace and runtime, and release both before the next case. The host owns compilation and execution only. Stag owns test selection, expected results and reporting. Keep LLVM optional for the Node bootstrap.

Exercise cold and repeated runs in different orders. Check both runtime archives against the same reference outputs. Keep tests for optimisation, linking, process effects, exit, timeouts and crashes on the isolated executable path. Record the number of programs and processes, compilation latency, execution time and memory for both paths. The JIT worker handles trusted test programs only.

### Extension points

| Change | Expected edits | Guard |
| --- | --- | --- |
| New syntactic sugar | Syntax and desugaring, origins, parser and formatter tests | Lower to an existing form only when evaluation order and diagnostics agree. |
| New primitive | One typed primitive definition with signature, effects, permitted stages and required target support. Implement target semantics by exhaustive matching. | Generate coverage cases from the catalogue. Missing support is an explicit diagnostic, never a guessed value. |
| New source operation | Surface type, checker rule, typed operation, lowering and tests | Exhaustive matches on closed variants force consumers to make a decision. |
| New backend | Consume Verified, provide target facts, emission and runtime bindings, register at the application boundary | Run shared behaviour tests and target-specific layout, error and ABI cases. |
| New editor query | Project information from Analysis with its snapshot | Compare with a clean analysis, including broken files. No second resolver. |

## Implementation sequence and design tests

1. **Source and project.** Build a library, two dependent targets and a disconnected target from an in-memory manifest. Test byte positions, comments, malformed input, file removal, new names, overlay close and deterministic module order. Run file and project queries under Sink from this step.
2. **Checked groups.** Implement a binding, function application, signatures and a failure. Check imports twice in different orders. Mutating inference in one client must not constrain the other. Exercise alias chains, abstract identity across seals, a rejected implicit candidate and recursive generalisation. Change a dependency from B to C without changing group membership. Edit C and B separately and verify the new edge and removal of the old one where dependencies are precise. Compare fresh and warm results.
3. **Execution.** Lower a small program once. Interpret its verified IR and emit JS from that same IR. Check both against independently specified outcomes to catch shared lowering bugs. Test evaluation order, tail calls, exceptions and rejected malformed IR. Change a library body with a stable signature. Verify transitive rechecking, changed runtime output and reuse of the disconnected target.
4. **Staging.** Exercise the nested demand example, Code.run across a seal, two splices and runtime sharing one initialisation, and a failed expansion with related spans. Compare output, identities and shared fuel with a clean run. Cancel between groups. Count an external effect in a splice that forces regrouping and another that demands a later definition. Verify one call per committed splice, stable identities, unchanged fuel accounting and no speculative editor call.
5. **Scale.** Add remaining language constructs in end-to-end slices. Exercise the compiler, Core and Sink as real projects. Record cold and warm latency, retained memory, generated JS size, stack depth and per-query work. Only then select finer cutoffs or checkpointing. Keep forced clean comparisons in the suite.

The first review should follow one change through the whole system, from a changed sealed implementation to a client's recheck and emitted bytes. Then follow one nested splice through Session. Any second lookup algorithm, copied mutable state across a query boundary or effect during speculation warrants redesign.
