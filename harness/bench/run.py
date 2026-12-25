"""Compare the pinned Stag benchmarks, checking results on every execution."""

import argparse
import errno
import json
import os
import pty
import re
import select
import signal
from contextlib import contextmanager
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

from cases import cases

# Runs JS-hosted Stag 2 tools with a deep stack.
ROOT = Path(__file__).resolve().parents[2]
HOST = str(ROOT / "bootstrap/node")
RUNTIME_A = Path(os.environ.get("STAG2_RUNTIME_A") or ROOT / "_build/libstag_rt.a").resolve()
RUNTIME_BC = Path(os.environ.get("STAG2_RUNTIME_BC") or ROOT / "_build/stag_rt.bc").resolve()

BACKENDS = ("treewalk", "runtime", "js1", "llvm0", "llvm", "interp2", "js2")
SCALE = dict(
    treewalk=1,
    runtime=1,
    js1=10,
    llvm=100,
    llvm0=100,
    jit=100,
    jit2=1,
    llvm2=1,
    native2=1,
    interp2=0.04,
    js2=1,
)


@contextmanager
def child(command, cwd, **streams):
    proc = subprocess.Popen(command, cwd=cwd, start_new_session=True, **streams)
    try:
        yield proc
    except BaseException:
        # A timed-out compiler can leave the linker or Clang running.
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.wait()
        raise


def timed(command, cwd, limit):
    """Use a terminal for line-buffered stdout on both Darwin and Linux."""
    start = time.perf_counter()
    stamps = []
    buf = b""
    with tempfile.TemporaryFile() as err:
        master, slave = pty.openpty()
        try:
            with child(command, cwd, stdout=slave, stderr=err) as proc:
                os.close(slave)
                slave = None
                while True:
                    left = limit - (time.perf_counter() - start)
                    if left <= 0 or not select.select([master], [], [], left)[0]:
                        raise TimeoutError(f"execution exceeded {limit}s")
                    try:
                        chunk = os.read(master, 4096)
                    except OSError as ex:
                        if ex.errno != errno.EIO:
                            raise
                        break
                    if not chunk:
                        break
                    now = time.perf_counter() - start
                    *lines, buf = (buf + chunk).split(b"\n")
                    for line in lines:
                        stamps.append((line.rstrip(b"\r").decode(), now))
                proc.wait(timeout=max(0.1, limit - (time.perf_counter() - start)))
        finally:
            os.close(master)
            if slave is not None:
                os.close(slave)
        if proc.returncode or buf:
            err.seek(0)
            raise ValueError(
                f"exit {proc.returncode}: {err.read(500).decode(errors='replace')} {stamps[:3]}"
            )
        err.seek(0)
        return stamps, err.read().decode(errors="replace")


class CoalescedMarkers(ValueError):
    pass


def measure(args, backend, case, path):
    for attempt in range(4):
        try:
            row = measure_batch(args, backend, case, path, 4**attempt)
        except CoalescedMarkers:
            if attempt == 3:
                raise
            continue
        if args.quick or not row["short_batch"] or attempt == 3:
            return row


def measure_batch(args, backend, case, path, multiplier):
    plan = case.plan
    long = plan.batch is None
    n = 1 if long else max(1, int(plan.batch * SCALE[backend]))
    if backend in ("llvm", "llvm0", "jit"):
        n *= plan.native_factor
    if backend == "llvm" and plan.llvm_batch:
        # O2 can simplify an entire counting loop to arithmetic.
        n = plan.llvm_batch
    n *= multiplier
    if args.quick:
        warmups = [] if long else [1]
        samples = 1 if long else args.samples or 3
    else:
        warmups = [n] * args.warmups
        samples = args.samples or 5
    source = path / "main.stag"
    build_code = plan.runs_code
    source.write_text(case.program(n, samples, warmups))
    interpreter = backend in ("treewalk", "runtime", "interp2", "native2")
    if backend == "native2":
        command = [args.native, source.name]
    elif backend == "interp2":
        command = [HOST, args.runner, source.name]
    elif interpreter:
        command = [args.host, backend, source.name]
    else:
        emitted = backend in ("jit2", "llvm2")
        compiler = (
            [HOST, args.compiler]
            if emitted or backend == "js2"
            else [args.root / "_build/default/bin/stag/main.exe"]
        )
        native = backend in ("llvm", "llvm0", "jit")
        target = (
            ["-O", "2" if backend == "llvm" else "0"] if native else ["--target=js"]
        )
        if emitted:
            target = ["--target=llvm"]
        if native and build_code:
            target.append("-runtime-codegen")
        output = "main.exe" if native else "main.mjs"
        if emitted:
            output = "program.ll"
        start = time.perf_counter()
        compile_command = (
            [args.host, "ir", source.name]
            if backend == "jit"
            else compiler + ["compile", *target, "-o", output, source.name]
        )
        with child(
            compile_command, path, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        ) as result:
            stdout, stderr = result.communicate(timeout=args.limit)
        compile_s = time.perf_counter() - start
        if result.returncode:
            raise ValueError(
                "compile: " + (stderr + stdout)[:500].decode(errors="replace")
            )
        if backend == "llvm2":
            with child(
                ["clang", "-O2", output, RUNTIME_A, "-pthread", "-lm", "-o", "main.exe"],
                path,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            ) as result:
                stdout, stderr = result.communicate(timeout=args.limit)
            compile_s = time.perf_counter() - start
            if result.returncode:
                raise ValueError(
                    "clang: " + (stderr + stdout)[:500].decode(errors="replace")
                )
            command = [path / "main.exe"]
        elif backend == "jit2":
            command = [args.jit, "--runtime-bitcode", RUNTIME_BC, output]
        elif backend == "jit":
            command = [
                args.jit,
                args.root / "_build/default/c_runtime/libstag_rt.a",
                "program.ll",
            ]
        else:
            command = [path / output] if native else ["node", output]
    stamps, stderr = timed(command, path, args.limit)
    metrics = {}
    if backend in ("jit", "jit2"):
        record = re.search(
            r"^case 0 compile_us (\d+) run_us (\d+) status 0$", stderr, re.M
        )
        if not record:
            raise ValueError("missing JIT timings: " + stderr[:500])
        metrics = dict(jit_compile_us=int(record[1]), jit_run_us=int(record[2]))
    if interpreter:
        if not stamps or stamps[0][0] != "ready":
            raise ValueError(f"no ready marker: {stamps[:4]}")
        compile_s = stamps.pop(0)[1]
    seconds = batches(stamps, plan.expected, samples, warmups)
    startup = stamps[0][1] - (compile_s if interpreter else 0)
    return dict(
        **metrics,
        result=plan.expected,
        batch=n,
        warmup_batches=warmups,
        prepare_ms=round(compile_s * 1000, 3),
        startup_ms=round(startup * 1000, 3) if startup else None,
        samples_ms=[round(s * 1000, 4) for s in seconds],
        short_batch=min(seconds) < 0.005,
        us=round(statistics.median(seconds) * 1e6 / n, 4),
    )


def batches(stamps, expected, samples, warmups):
    if len(stamps) != 3 * (samples + len(warmups)):
        raise ValueError(f"unexpected output: {stamps[:6]}")
    seconds = []
    for i in range(0, len(stamps), 3):
        (a, start), (b, end), (answer, _) = stamps[i : i + 3]
        if (a, b, answer) != ("start", "stop", str(expected)):
            raise ValueError(f"expected {expected}, got {stamps[i:i + 3]}")
        if i < 3 * len(warmups):
            continue
        seconds.append(end - start)
    if 0 in seconds:
        raise CoalescedMarkers("coalesced markers, increase batch size")
    return seconds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("root", "host", "runner", "compiler"):
        parser.add_argument("--" + arg, type=Path, required=True)
    parser.add_argument("--jit", type=Path)
    parser.add_argument("--native", type=Path)
    parser.add_argument(
        "--quick", action="store_true", help="one cold sample for 1M loops and calls"
    )
    parser.add_argument("--samples", type=int)
    parser.add_argument("--warmups", type=int, default=3)
    parser.add_argument("--limit", type=float, default=180)
    parser.add_argument(
        "--backend", choices=BACKENDS + ("jit", "native2", "jit2", "llvm2"), action="append"
    )
    parser.add_argument("--case", action="append")
    args = parser.parse_args()
    for key in ("root", "host", "runner", "compiler", "jit", "native"):
        value = getattr(args, key)
        if value is not None:
            setattr(args, key, value.resolve())
    enabled = list(BACKENDS)
    if args.jit:
        enabled.append("jit")
    if args.native:
        enabled.append("native2")
    optional = {"llvm2"}
    if args.jit:
        optional.add("jit2")
    if args.backend and set(args.backend) - set(enabled) - optional:
        parser.error("supply --jit or --native for optional backends")
    if (
        (args.samples is not None and args.samples < 1)
        or args.limit <= 0
        or args.warmups < 0
    ):
        parser.error("expected positive samples and limit")
    suite = list(cases(args.root / "bench"))
    if args.case and set(args.case) - {c.name for c in suite}:
        parser.error("unknown case")
    failed = False
    for case in sorted(suite, key=lambda c: c.plan.batch is None):
        if args.case and case.name not in args.case:
            continue
        for backend in args.backend or enabled:
            row = dict(case=case.name, backend=backend, quick=args.quick)
            unsupported = case.plan.unsupported(backend)
            if unsupported:
                row["unsupported"] = unsupported
            else:
                try:
                    with tempfile.TemporaryDirectory() as path:
                        row.update(measure(args, backend, case, Path(path).resolve()))
                except (
                    ValueError,
                    TimeoutError,
                    subprocess.TimeoutExpired,
                    OSError,
                ) as ex:
                    failed = True
                    row["error"] = str(ex)
            print(json.dumps(row), flush=True)
    raise SystemExit(int(failed))


def terminate(signum, frame):
    # Unwind child() so a harness deadline also stops detached process groups.
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, terminate)
    main()
