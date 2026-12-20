# Checked standard library

The standard library (`stdlib/prelude/prelude.stag` and `stdlib/core/*.stag(i)`) from [stag-stdlib](https://github.com/evan-a-w/stag-stdlib) is vendored unchanged under `vendor/stdlib`, pinned in [pins](pins).

The compiler embeds the vendored prelude foundation and selected Core implementation sources in `frontend/check/prelude_source.stag`. The Stag 2 parser and checker process these sources. Regenerating and checking the embedded asset works offline directly from `vendor/stdlib` with no external checkouts required:

```sh
python3 -B bootstrap/update-stdlib.py
python3 -B bootstrap/update-stdlib.py --check
```

To refresh `vendor/stdlib` from a local `stag-stdlib` checkout and regenerate `frontend/check/prelude_source.stag`, run from the Stag 2 root:

```sh
STDLIB_ROOT=/path/to/stag-stdlib bootstrap/update-stdlib.sh COMMIT
```

Set `STDLIB_ROOT` when running `bootstrap/check.sh` to verify that `vendor/stdlib` matches the pinned Git archive.

The generator selects option, result, step and the Free, Copy, Eq, Ord, Hash and Show contracts and helper functions. The checker supplies list, box, offset, never and built-in exceptions separately. The [generator](update-stdlib.py) lists the pinned runtime modules. They include the scalar modules, collections and mutable containers, graph algorithms, sequences and S-expressions. The generator includes the pinned Copy, Free and Sexp derivation code. Stag 2 evaluates these generators against reflected declarations. Support for the generated syntax is incomplete. The pinned interfaces depend on signature macros and are not yet checked, so implementation details such as internal helper modules can be visible. `Int.of_string_exn` and `Core.Int.of_string_exn` share [a checked decimal parser](int_of_string.stag.in) in the foundation. Other integer operations use the primitive namespace, with ordinary module shadowing.

Core.Seq exercises forward type references between its delayed sequence and node types. Within a group of type declarations the checker reserves identities first, expands aliases and computes by-value parameter masks before it checks for infinite layouts. A module or include declaration closes the current group.

Core.Map and Core.Lru exercise mode parameters in type declarations. A mode argument supplies the stage and provenance of stored data. The checker instantiates both axes at each use, preserving any constraints imposed by the declaration. For example, `type fn['m : mode] = unit -> string @ 'm` permits `fn[portable]` and rejects `fn[const]` because a function computes its result at run time. The checker tracks variance through recursive declarations. Immutable field bounds permit widening, while pointers to mutable cells require equal bounds.

The syntax traversal collects references to other pinned modules. The checker loads their dependencies first, grouping mutually dependent sources in one lexical scope. For example, Sexp uses the parser and printer, which consume the constructors that Sexp defines. A whole-module alias selects all of Core. Each checked library unit is cached under a private owner and shares the foundation. The linker combines units by identity and selects the bindings reachable from the program. Primitive lookup under `Prim` is restricted to library checking.

After building the CLI, use a fresh output directory to check decimal limits, invalid inputs, exceptions, module dependencies, higher-order calls, S-expression parsing, printing and syntax errors in the interpreter and generated JS.

```sh
bash bootstrap/test-stdlib.sh _build/stag2.mjs _build/stdlib-test
```
