"""Build standalone programs from the pinned let%bench declarations."""

import re
from pathlib import Path
from dataclasses import dataclass


@dataclass(frozen=True)
class Plan:
    expected: int
    batch: int | None
    observe: str = "x"
    requires: str | None = None
    native_factor: int = 1
    llvm_batch: int | None = None

    def unsupported(self, backend):
        if backend in ("interp2", "native2", "js2"):
            return self.requires
        if self.requires == "runtime codegen" and backend in ("jit", "js1"):
            return "Stag.Code.run requires a linked executable"
        return None


@dataclass(frozen=True)
class Case:
    name: str
    definitions: str
    expression: str
    plan: Plan

    def program(self, n, samples, warmups):
        # Run a tail-recursive batch of the original expression. Only its last
        # result is reduced for printing, after the end-of-batch marker.
        loop = f"""
let operation _ = {self.expression}
let jobs = [|operation|]

let batch repetitions =
  let go left =
    let value = jobs.[0] left in
    match Int.equal left 1 with
    | true -> value
    | false -> go (Int.sub left 1)
  in
  go repetitions

let report x = print_endline (Int.to_string ({self.plan.observe}))

let sample n =
  print_endline "start";
  let value = batch n in
  print_endline "stop";
  report value

let main =
"""
        batches = [f"  sample {size}" for size in [*warmups, *([n] * samples)]]
        return self.definitions + loop + ";\n".join(batches) + "\n"


STRING_DIGEST = """
let mix h v = Int.rem (Int.add (Int.mul h 257) v) 1000000007

let string_digest h s =
  let len = String.length s in
  let loop i acc =
    match Int.equal i len with
    | true -> acc
    | false -> loop (Int.add i 1) (mix acc (Char.code (String.get s i)))
  in
  loop 0 (mix h len)
"""

TREE_DIGEST = """
let tree_digest h e =
  match e with
  | Num n -> mix (mix h 1) n
  | Var s -> string_digest (mix h 2) s
  | Add *(a, b) -> tree_digest (tree_digest (mix h 3) a) b
  | Mul *(a, b) -> tree_digest (tree_digest (mix h 4) a) b
"""


def checksum(values):
    h = 0
    for v in values:
        h = (257 * h + v) % 1000000007
    return h


def simplified(depth):
    # Preorder encoding of the expected normal form. The simplifier checks
    # identities before visiting children, so odd levels retain Mul(_, Num 1).
    if depth == 0:
        return [2, 1, ord("x")]
    child = simplified(depth - 1)
    if depth % 2:
        return [4, *child, 1, 1]
    return [3, *child, *child]


def cases(root):
    seen = set()
    # Auxiliary checks observe non-scalar results outside the timed batch.
    checks = {
        "fib/10": Plan(55, 100, native_factor=20),
        "fib/15": Plan(610, 10, native_factor=20),
        "fib/20": Plan(6765, 1, native_factor=20),
        "tail loop 1M": Plan(1000000, None, llvm_batch=1000000),
        "handler tail loop 1M": Plan(1000000, None),
        "simplify": Plan(
            checksum([*simplified(10), 96]),
            50,
            "mix (tree_digest 0 x) (eval env x)",
        ),
        "eval": Plan(96, 60),
        "classify 1000": Plan(1500, 5, requires="polymorphic variants"),
        "power 16": Plan(43046721, 500, native_factor=20),
        "staged power 16": Plan(43046721, 5000, requires="staging"),
        "spower 16": Plan(43046721, 50, "Stag.Code.run x", requires="runtime codegen"),
        "count_char": Plan(300, 3),
        "field updates": Plan(
            checksum([sum(range(1001)), 1000]),
            1,
            "Int.add (Int.mul 257 x.total) x.other",
        ),
        "array growth": Plan(
            checksum([1000, *(i * i for i in range(1000))]),
            1,
            "observe_array x",
        ),
        "local counter": Plan(sum(range(1000)), 1),
    }
    seq = []
    seed = 42
    for i in range(1000):
        seed = (seed * 1103515245 + 12345) % 1000003
        seq.append(seed)

    def digest(values):
        h = 0
        for v in values:
            h = (31 * h + v) % 1000003
        return h

    for n in (100, 1000):
        digits = "".join(map(str, range(n))).encode("ascii")
        checks[f"concat_ints/{n}"] = Plan(
            checksum([len(digits), *digits]),
            10000 // n,
            "string_digest 0 x",
        )
        checks[f"sort {n}"] = Plan(
            digest(sorted(seq[:n])), 5 if n == 100 else 1, "digest x 0"
        )
    checks["rev_append 1000"] = Plan(digest(seq), 5, "digest x 0")
    pinned = sorted((root / "programs").glob("*.stag"))
    additions = sorted(Path(__file__).with_name("workloads").glob("*.stag"))
    for path in pinned + additions:
        text = path.read_text()
        defs, _, _ = text.partition("let%bench")
        if path.stem == "sort":
            defs += """
let digest l h =
  match l with
  | [] -> h
  | Cons *(x, xs) -> digest xs (Int.rem (Int.add (Int.mul h 31) x) 1000003)
"""
        for line in text.splitlines():
            if not line.startswith("let%bench"):
                continue
            name, var, args, expr = re.fullmatch(
                r'let%bench "([^"]+)"(?: (\w+) in \[([0-9; ]+)\])? = (.+)', line
            ).groups()
            for arg in args.split("; ") if args else [None]:
                label = f"{name}/{arg}" if arg else name
                body = f"let {var} = {arg} in {expr}" if arg else expr
                prefix = defs
                # Keep independent cases runnable without polymorphic variants or staging.
                if label in ("eval", "simplify"):
                    prefix = defs[: defs.index("let classify ")]
                if label == "simplify":
                    prefix += STRING_DIGEST + TREE_DIGEST
                if name == "concat_ints":
                    prefix += STRING_DIGEST
                if label == "power 16":
                    prefix = defs[: defs.index("let spower ")]
                if label in seen:
                    raise ValueError(f"duplicate benchmark {label}")
                seen.add(label)
                yield Case(label, prefix, body, checks[label])
    if seen != checks.keys():
        raise ValueError(f"missing benchmarks {checks.keys() - seen}")
    calls = (root / "calls/calls.stag").read_text()
    prefix, body = calls.split("let main =")
    loop, output = body.split("  print_endline")
    if output.strip() != "(Int.to_string (loop 0 0))":
        raise ValueError("unexpected calls driver")
    yield Case(
        "calls",
        prefix + "let calls _ =" + loop + "  loop 0 0\n",
        "calls 0",
        Plan(1000 * (1001000 + 1000) % 1000003, None),
    )
