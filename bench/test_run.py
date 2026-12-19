import unittest
import sys
import signal

from types import SimpleNamespace
from unittest.mock import patch

from run import CoalescedMarkers, batches, child, measure


class BatchTests(unittest.TestCase):
    def test_failed_case_terminates_its_process_group(self):
        with self.assertRaises(TimeoutError):
            with child(
                [sys.executable, "-c", "import signal; signal.pause()"], "."
            ) as proc:
                raise TimeoutError()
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

    def test_truncated_output(self):
        with self.assertRaisesRegex(ValueError, "unexpected output"):
            batches([("start", 1), ("stop", 2)], 42, 1, [])


if __name__ == "__main__":
    unittest.main()
