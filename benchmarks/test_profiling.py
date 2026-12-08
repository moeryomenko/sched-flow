import unittest

from profiling import counter_read, record_event_results


class CounterTests(unittest.TestCase):
    def test_partial_recording_reports_dropped_event(self):
        events = record_event_results(
            ["ibs_op//u", "cycles"],
            {"cycles:u"},
            "Failure to open event 'ibs_op//u' in per-thread mode",
        )
        self.assertEqual(events[0]["reason"], "unsupported-event-scope")
        self.assertEqual(events[1], {"event": "cycles", "status": "available"})

    def test_scaled_and_normalized_in_same_scope(self):
        record = counter_read("cycles", "count", (240, 100, 40), useful_work=12)
        self.assertEqual(record["status"], "available")
        self.assertEqual(record["scaling_ratio"], [100, 40])
        self.assertEqual(record["scaled"], 600)
        self.assertEqual(record["per_useful_operation"], 50)
        self.assertTrue(record["multiplexed"])

    def test_zero_counter_and_zero_running_are_distinct(self):
        self.assertEqual(counter_read("cycles", "count", (0, 100, 100))["scaled"], 0)
        record = counter_read("cycles", "count", (0, 100, 0))
        self.assertEqual(record["reason"], "counter-did-not-run")
        self.assertNotIn("scaled", record)

    def test_bad_timing_and_absent_work_do_not_fabricate_values(self):
        self.assertEqual(
            counter_read("cycles", "count", (1, 10, 11))["status"], "invalid"
        )
        self.assertNotIn(
            "per_useful_operation",
            counter_read("cycles", "count", (1, 10, 10), useful_work=0),
        )

    def test_kernel_errors_are_classified(self):
        import errno

        for error, reason in (
            (errno.EPERM, "permission-denied"),
            (errno.EACCES, "permission-denied"),
            (errno.EOPNOTSUPP, "unsupported"),
            (errno.EMFILE, "open-failed"),
        ):
            with self.subTest(error=error):
                self.assertEqual(
                    counter_read("cycles", "count", open_error=error)["reason"],
                    reason,
                )

    def test_external_stat_preserves_unavailable_and_rounded_scaling(self):
        from pathlib import Path
        import tempfile

        from profiling import read_stat_capture

        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "raw.csv"
            output.write_text(
                "240;;cycles:u;40;40.00;;\n" "<not supported>;;ref-cycles:u;0;0.00;;\n"
            )
            screened = read_stat_capture(output)
        self.assertEqual(screened["status"], "available")
        self.assertEqual(screened["counters"][0]["scaled_estimate_decimal"], "6E+2")
        self.assertEqual(screened["counters"][1]["reason"], "not-supported")
        self.assertNotIn("time_enabled_ns", screened["counters"][0])
