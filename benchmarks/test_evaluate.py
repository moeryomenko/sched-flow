import unittest

from evaluate import describe, summarize, validate_events
from load import generate


class MeasurementTests(unittest.TestCase):
    def test_outcome_accounting_uses_the_scheduled_offer_cohort(self):
        offers = [
            {"id": index, "kind": "scan", "offer_ns": 10, "deadline_ns": deadline}
            for index, deadline in enumerate((30, 30, 30, 30, 30, 110, 30, 30))
        ]
        events = [
            {"id": 0, "submit_ns": 11, "start_ns": 15, "finish_ns": 30},
            {"id": 1, "submit_ns": 12, "reject_ns": 12},
            {"id": 2, "submit_ns": 13, "expire_ns": 30},
            {"id": 3, "submit_ns": 14, "start_ns": 95, "finish_ns": 101},
            {"id": 5, "submit_ns": 15},
            {"id": 6, "submit_ns": 16, "start_ns": 17, "finish_ns": 32},
            {"id": 7, "submit_ns": 101},
        ]
        metrics = summarize(offers, events, 100)

        self.assertEqual(metrics["offered"], 8)
        self.assertEqual(metrics["completed"], 2)
        self.assertEqual(metrics["on_time"], 1)
        self.assertEqual(metrics["rejected"], 1)
        self.assertEqual(metrics["expired"], 1)
        self.assertEqual(metrics["never_submitted"], 2)
        self.assertEqual(metrics["accepted_due"], 4)
        self.assertEqual(metrics["accepted_misses"], 3)
        self.assertEqual(metrics["all_offer_deadline_failures"], 6)
        self.assertEqual(metrics["unfinished_age_ns"]["n"], 2)
        self.assertEqual(metrics["unfinished_age_ns"]["max"], 90)
        self.assertEqual(metrics["offer_to_finish_ns"]["max"], 22)
        self.assertEqual(metrics["queue_ns"]["n"], 3)
        self.assertIsNone(metrics["offer_to_finish_ns"]["p99"])

    def test_tail_support_boundary(self):
        self.assertIsNone(describe(range(9_999))["p99"])
        self.assertEqual(describe(range(10_000))["p99"], 9_899)

    def test_event_validation_refuses_duplicate_and_impossible_outcomes(self):
        offers = [{"id": 0, "offer_ns": 10, "deadline_ns": 30}]
        event = {"id": 0, "submit_ns": 12, "start_ns": 14, "finish_ns": 101}
        validate_events(offers, [event], 100)
        with self.assertRaisesRegex(ValueError, "duplicate"):
            validate_events(offers, [event, event], 100)
        with self.assertRaisesRegex(ValueError, "invalid"):
            validate_events(offers, [event | {"reject_ns": 12}], 100)
        with self.assertRaisesRegex(ValueError, "invalid"):
            validate_events(offers, [event | {"start_ns": 30}], 100)

    def test_calibration_and_evaluation_use_distinct_fixed_inputs(self):
        traces = [
            generate(split, repeat)
            for split in ("calibration", "evaluation")
            for repeat in range(3)
        ]
        self.assertEqual(
            {trace["seed"] for trace in traces}, {101, 102, 103, 701, 702, 703}
        )
        for trace in traces:
            self.assertEqual(trace, generate(trace["split"], trace["repeat"]))
            times = [offer["offer_ns"] for offer in trace["offers"]]
            self.assertEqual(
                len(times), 4125 if trace["split"] == "calibration" else 6250
            )
            self.assertEqual(times, sorted(set(times)))
            self.assertLess(times[-1], trace["window_ns"])


if __name__ == "__main__":
    unittest.main()
