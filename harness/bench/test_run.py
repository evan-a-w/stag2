import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
import sys
import signal

from types import SimpleNamespace
from unittest.mock import patch

import run
from cases import Case, Plan
from run import CoalescedMarkers, batches, child, measure, measure_batch


class BatchTests(unittest.TestCase):
    def test_failed_case_terminates_its_process_group(self):
        with self.assertRaises(TimeoutError):
            with child(
                [sys.executable, "-c", "import signal; signal.pause()"], "."
            ) as proc:
                raise TimeoutError()
        self.assertEqual(proc.returncode, -signal.SIGKILL)

    def test_deadline_terminates_its_process_group(self):
        with self.assertRaises(SystemExit) as exit_status:
            with child([sys.executable, "-c", "import signal; signal.pause()"], ".") as proc:
                run.terminate(signal.SIGTERM, None)
        self.assertEqual(exit_status.exception.code, 128 + signal.SIGTERM)
        self.assertEqual(proc.returncode, -signal.SIGKILL)

    def test_verification_and_warmup_are_excluded(self):
        events = [
            ("start", 1),
            ("stop", 2),
            ("42", 10),
            ("start", 11),
            ("stop", 14),
            ("42", 22),
        ]
        self.assertEqual(batches(events, 42, 1, [3]), [3])

    def test_warmup_must_still_be_correct(self):
        events = [
            ("start", 1),
            ("stop", 2),
            ("0", 3),
            ("start", 4),
            ("stop", 5),
            ("42", 6),
        ]
        with self.assertRaisesRegex(ValueError, "expected 42"):
            batches(events, 42, 1, [1])

    def test_no_zero_sample_on_coalesced_markers(self):
        with self.assertRaisesRegex(ValueError, "coalesced"):
            batches([("start", 1), ("stop", 1), ("42", 2)], 42, 1, [])

    def test_coalescing_cannot_hide_a_later_wrong_answer(self):
        events = [
            ("start", 1),
            ("stop", 1),
            ("42", 2),
            ("start", 3),
            ("stop", 4),
            ("0", 5),
        ]
        with self.assertRaisesRegex(ValueError, "expected 42"):
            batches(events, 42, 2, [])

    @patch("run.measure_batch")
    def test_retry_only_short_or_coalesced_measurements(self, run):
        args = SimpleNamespace(quick=False)
        run.side_effect = [
            CoalescedMarkers(),
            {"short_batch": True},
            {"short_batch": False},
        ]
        self.assertFalse(measure(args, "js1", None, None)["short_batch"])
        self.assertEqual([c.args[-1] for c in run.call_args_list], [1, 4, 16])

    @patch("run.measure_batch", side_effect=ValueError("wrong result"))
    def test_incorrect_output_is_fatal(self, run):
        with self.assertRaisesRegex(ValueError, "wrong result"):
            measure(SimpleNamespace(quick=False), "js2", None, None)
        run.assert_called_once()

    @patch("run.timed")
    @patch("run.child")
    def test_emitted_native_backends(self, child_mock, timed_mock):
        args = SimpleNamespace(
            root=Path("."), jit="worker", compiler="stag2.mjs", limit=10,
            quick=True, samples=1,
        )
        compiler = child_mock.return_value.__enter__.return_value
        compiler.returncode = 0
        compiler.communicate.return_value = b"", b""
        events = [("start", 1), ("stop", 2), ("42", 3)]
        timed_mock.return_value = events, "case 0 compile_us 10 run_us 21 status 0\n"
        case = Case("answer", "", "42", Plan(42, None))
        with TemporaryDirectory() as directory:
            path = Path(directory)
            jit = measure_batch(args, "jit2", case, path, 1)
            self.assertEqual(jit["jit_run_us"], 21)
            self.assertEqual(timed_mock.call_args.args[0], [
                "worker", "--runtime-bitcode", run.RUNTIME_BC, "program.ll",
            ])
            aot = measure_batch(args, "llvm2", case, path, 1)
            self.assertEqual(timed_mock.call_args.args[0], [path / "main.exe"])
            self.assertEqual(jit["result"], aot["result"])
            commands = [c.args[0] for c in child_mock.call_args_list]
            self.assertEqual(commands[0], [
                run.HOST, "stag2.mjs", "compile", "--target=llvm", "-o", "program.ll", "main.stag",
            ])
            self.assertEqual(commands[0], commands[1])
            self.assertEqual(commands[2], [
                "clang", "-O2", "program.ll", run.RUNTIME_A, "-pthread", "-lm", "-o", "main.exe",
            ])
            timed_mock.return_value = events, ""
            with self.assertRaisesRegex(ValueError, "missing JIT timings"):
                measure_batch(args, "jit2", case, path, 1)
            timed_mock.return_value = [*events[:2], ("43", 3)], ""
            with self.assertRaisesRegex(ValueError, "expected 42"):
                measure_batch(args, "llvm2", case, path, 1)

    def test_running_generated_code(self):
        plan = Plan(43046721, 50, "Stag.Code.run x", runs_code=True)
        for backend in ("interp2", "native2", "js2", "llvm2", "jit2", "llvm"):
            self.assertIsNone(plan.unsupported(backend))
        for backend in ("jit", "js1"):
            self.assertIn("linked executable", plan.unsupported(backend))

    def test_truncated_output(self):
        with self.assertRaisesRegex(ValueError, "unexpected output"):
            batches([("start", 1), ("stop", 2)], 42, 1, [])


if __name__ == "__main__":
    unittest.main()
