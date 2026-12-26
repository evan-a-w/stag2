"""Embed the supported standard library from stag-stdlib/stdlib."""

import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
STDLIB = ROOT / "stag-stdlib/stdlib"
TARGET = ROOT / "frontend/check/prelude_source.stag"
MODULES = (
    "int",
    "bool",
    "char",
    "option",
    "list",
    "result",
    "string",
    "nonempty_list",
    "seq",
    "copy_free_derive",
    "copy",
    "free",
    "sexp_derive",
    "sexp",
    "sexp_parser",
    "sexp_printer",
    "bytes",
    "buffer",
    "bitset",
    "deque",
    "queue",
    "doubly_linked",
    "vec",
    "stack",
    "heap",
    "union_find",
    "hashtbl",
    "hash_set",
    "intern",
    "graph",
    "memo",
    "worklist",
    "map",
    "ordered_map",
    "set",
    "multimap",
    "trie",
    "lru",
)


def library_source(name):
    return (STDLIB / f"{name}.stag").read_text()


def fixed_integer(module, width, signed):
    # Operations use the existing wrapping int primitives. The input and
    # output conversions give them the intended sign and width.
    lines = [
        f"module {module} = struct",
        f"  let of_int = Prim.{module}.of_int",
        f"  let to_int = Prim.{module}.to_int",
    ]
    wide_unsigned = not signed and width == 64
    if wide_unsigned:
        # Only the original word may exceed the signed range.
        lines += [
            "  let to_string x =",
            "    let n = to_int x in",
            "    let q = Unsafe.Int.udiv n 10 in",
            "    match Prim.Int.equal q 0 with",
            "    | true -> Prim.Int.to_string n",
            "    | false -> Prim.String.append (Prim.Int.to_string q)",
            "        (Prim.Int.to_string (Unsafe.Int.urem n 10))",
        ]
    else:
        lines.append("  let to_string x = Prim.Int.to_string (to_int x)")
    for op in ("neg", "bnot"):
        lines.append(f"  let {op} x = of_int (Prim.Int.{op} (to_int x))")
    for op in ("add", "sub", "mul", "div", "rem", "band", "bor", "bxor"):
        if wide_unsigned and op in ("div", "rem"):
            lines += [
                f"  let {op} x y =",
                "    match to_int y with",
                "    | 0 -> raise Division_by_zero",
                f"    | d -> of_int (Unsafe.Int.u{op} (to_int x) d)",
            ]
        else:
            lines.append(f"  let {op} x y = of_int (Prim.Int.{op} (to_int x) (to_int y))")
    for op in ("compare", "equal", "lt", "le", "gt", "ge"):
        if wide_unsigned and op == "compare":
            lines += [
                "  let compare x y =",
                "    match Prim.Int.ult (to_int x) (to_int y) with",
                "    | true -> -1",
                "    | false -> match Prim.Int.equal (to_int x) (to_int y) with true -> 0 | false -> 1",
            ]
        else:
            pred = "u" + op if wide_unsigned and op != "equal" else op
            lines.append(f"  let {op} x y = Prim.Int.{pred} (to_int x) (to_int y)")
    raw = "(to_int x)"
    logical = f"(Prim.Int.band {raw} {(1 << width) - 1})" if signed and width < 64 else raw
    shifts = [("lsl", raw), ("lsr", logical)]
    if signed:
        shifts.append(("asr", raw))
    for op, operand in shifts:
        lines += [
            f"  let {op} x n =",
            f"    match (Prim.Int.ge n 0, Prim.Int.lt n {width}) with",
            f"    | true, true -> of_int (Unsafe.Int.{op} {operand} n)",
            f'    | _ -> raise (Invalid_argument "{module}: shift count out of range")',
        ]
    return "\n".join([*lines, "end", ""])


def generate():
    prelude = library_source("prelude/prelude")

    def section(start, stop):
        first = prelude.index(start)
        last = prelude.index(stop, first)
        return prelude[first:last]

    # Extend only the pinned literal variant. Keep the rest of the reflected
    # syntax, including inter-module comments, exactly as supplied upstream.
    literals = section("  module Lit = struct", "  module Expr = struct")
    header, variant, close, rest = literals.split("\n", 3)
    if not variant.startswith("    type t = ") or close != "  end":
        raise ValueError("review the Stag.Lit extension for this standard library revision")
    scalar_cases = ("I32", "U32", "F32", "F64", "I8", "U8", "I16", "U16", "I64", "U64")
    integers = [(name, int(name[1:]), name.startswith("I"))
                for name in scalar_cases if name.startswith(("I", "U"))]
    for case in scalar_cases:
        if case in variant.split():
            raise ValueError(f"Stag.Lit.{case} is already provided by the standard library")
    extra = "      " + " ".join(f"| {case} of {case.lower()}" for case in scalar_cases)
    literals = "\n".join((header, variant, extra, close, rest))

    # Binder tokens are ordinary opaque allocations. Only the expander
    # observes their identity, and only within one returned syntax tree.
    expr = section("  module Expr = struct", "  module Code = struct")
    variant = "      | Yield_from of ptr[t * t]"
    if expr.count(variant) != 1:
        raise ValueError("review the reflected expression extension")
    expr = expr.replace(variant, variant + """
      | Bound of binder
      | Let_fresh of ptr[binder * t * t]

    let bound token = Bound token
    let let_fresh token rhs body = Let_fresh (Ptr.make (token, rhs, body))""")

    # The checker supplies box, offset, list, never and built-in exceptions.
    # Seal the token before checking the recursive syntax family. Its
    # representation must already be hidden when Expr's fields are resolved.
    references = section("module Stag = struct\n", "  module Internal = struct")
    path = "    let path = Intrinsic.type_ref_path"
    if references.count(path) != 1:
        raise ValueError("review the type reference API")
    references = references.replace(path, path + "\n    let fingerprint = Intrinsic.type_ref_fingerprint")
    for kind in ("type", "value", "constructor", "field"):
        name = f"    let name = Intrinsic.{kind}_ref_name"
        if references.count(name) != 1:
            raise ValueError(f"review the {kind} reflection API")
        key = f"Intrinsic.{kind}_ref_identity"
        references = references.replace(name, name + f"\n    let equal a b = Prim.String.equal ({key} a) ({key} b)")

    foundation = (
        section("type option[", "type never =")
        + section("type step[", "let absurd ")
        + section("module type Free =", "(* Raised by prims")
        + section("module type Coroutine =", "implicit module Coroutine_frame")
        + (ROOT / "bootstrap/coroutine.stag.in").read_text()
        + "module Unsafe = struct\n"
        + section("  module Int = struct\n    let lsl =", "  module Raw_ptr =")
        + "end\n"
        + (ROOT / "bootstrap/int_of_string.stag.in").read_text()
        + "".join(fixed_integer(*spec) for spec in integers)
        + (ROOT / "bootstrap/array.stag.in").read_text()
        + section("  let empty (_ : unit) = [| |]", "\nimplicit module Unit_ord :")
        + section("module Shared = struct", "module Offset = struct")
        + section("implicit module Unit_ord :", "module Stag = struct\n")
        + """module Syntax_binder : sig
  type t
  val fresh : string -> t
  val hint : t -> string
end = struct
  type t = ptr[string]
  let fresh hint = Ptr.make hint
  let hint (token : t) = token.*
end

"""
        + references
        + """  type binder = Syntax_binder.t
  module Binder = Syntax_binder

"""
        + literals
        + expr
        + (ROOT / "bootstrap/macro_diagnostics.stag.in").read_text()
        + (ROOT / "bootstrap/inspection.stag.in").read_text() + "\n"
        + (ROOT / "bootstrap/typed_tree.stag.in").read_text()
        + "\n"
        + section("  module Type = struct", "  module Layout = struct")
        + section("  module Internal = struct", "  module Lit = struct")
        + "end\n"
    )

    def literal(source):
        if "|stdlib}" in source:
            raise ValueError("embedded source contains its string delimiter")
        return "{stdlib|\n" + source + "|stdlib}"

    pieces = [
        "(* Generated by bootstrap/update-stdlib.py from stag-stdlib/stdlib. *)\n",
        "let foundation = " + literal(foundation + "\nmodule Core = struct end\n") + "\n",
        "\nlet modules = [\n",
    ]
    for name in MODULES:
        source = library_source(f"core/{name}")
        if name == "int":
            if source.count("Prim.Int.of_string_exn") != 2:
                raise ValueError("review the Int.of_string_exn bootstrap implementation")
            source = source.replace("Prim.Int.of_string_exn", "Int.of_string_exn")
        pieces.append(f'  ("{name.capitalize()}", {literal(source)});\n')
    pieces.append("]\n")
    return "".join(pieces)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    if not (STDLIB / "prelude/prelude.stag").is_file():
        parser.error("missing stag-stdlib sources, run git submodule update --init --recursive")
    generated = generate()
    if args.check:
        if TARGET.read_text() != generated:
            parser.error("regenerate the standard library with bootstrap/update-stdlib.py")
    else:
        TARGET.write_text(generated)
