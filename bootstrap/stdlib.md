# Checked standard library

The [Stag standard library](https://github.com/evan-a-w/stag-stdlib) is pinned as the top-level `stag-stdlib` submodule. Initialise it with `git submodule update --init stag-stdlib`.

The compiler embeds the prelude foundation and selected Core implementations from `stag-stdlib/stdlib` in `frontend/check/prelude_source.stag`. Stag 2 parses and checks these sources. After changing the standard library revision, regenerate the embedded asset and check it offline.

```sh
python3 -B bootstrap/update-stdlib.py
python3 -B bootstrap/update-stdlib.py --check
```

Commit the submodule revision and regenerated asset together. Refresh the compiler seed as described in the [README](../README.md).

The generator selects option, result, step and the Free, Copy, Eq, Ord, Hash and Show contracts and helper functions. The checker supplies list, box, offset, never and built-in exceptions separately. The [generator](update-stdlib.py) lists the pinned runtime modules. They include the scalar modules, collections and mutable containers, graph algorithms, sequences and S-expressions. The generator includes the pinned Copy, Free and Sexp derivation code. Stag 2 evaluates these generators against reflected declarations. Support for the generated syntax is incomplete. The pinned interfaces depend on signature macros and are not yet checked, so implementation details such as internal helper modules can be visible. `Int.of_string_exn` and `Core.Int.of_string_exn` share [a checked decimal parser](int_of_string.stag.in) in the foundation. Other integer operations use the primitive namespace, with ordinary module shadowing.

Core.Seq exercises forward type references between its delayed sequence and node types. Within a group of type declarations the checker reserves identities first, expands aliases and computes by-value parameter masks before it checks for infinite layouts. A module or include declaration closes the current group.

Core.Map and Core.Lru exercise mode parameters in type declarations. A mode argument supplies the stage and provenance of stored data. The checker instantiates both axes at each use, preserving any constraints imposed by the declaration. For example, `type fn['m : mode] = unit -> string @ 'm` permits `fn[portable]` and rejects `fn[const]` because a function computes its result at run time. The checker tracks variance through recursive declarations. Immutable field bounds permit widening, while pointers to mutable cells require equal bounds.

The syntax traversal collects references to other pinned modules. The checker loads their dependencies first, grouping mutually dependent sources in one lexical scope. For example, Sexp uses the parser and printer, which consume the constructors that Sexp defines. A whole-module alias selects all of Core. Each checked library unit is cached under a private owner and shares the foundation. The linker combines units by identity and selects the bindings reachable from the program. Primitive lookup under `Prim` is restricted to library checking.

After building the CLI, use a fresh output directory to check decimal limits, invalid inputs, exceptions, module dependencies, higher-order calls, S-expression parsing, printing and syntax errors in the interpreter and generated JS.

```sh
make js
bash bootstrap/test-stdlib.sh _build/stag2.mjs _build/stdlib-test
```
