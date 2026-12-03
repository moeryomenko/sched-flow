import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).with_name("io-workloads")))
from replay import generate, native_delays, reconcile, validate_ledger


class IoWorkloadTests(unittest.TestCase):
    def test_schedule_is_absolute_and_can_offer_a_burst(self):
        trace = generate("file", seed=29, count=3, spacing_ns=0)
        self.assertEqual(trace, generate("file", seed=29, count=3, spacing_ns=0))
        self.assertEqual([offer["offer_ns"] for offer in trace["offers"]], [0] * 3)
        validate_ledger(trace)
        trace["offers"][1]["id"] = 0
        with self.assertRaises(ValueError):
            validate_ledger(trace)

    def test_reconciles_cutoff_without_counting_a_send_as_delivery(self):
        trace = generate("tcp", count=5, spacing_ns=0, window_ns=100, deadline_ns=70)
        rows = [
            {"id": 0, "attempt_ns": 10, "accept_ns": 20, "delivery_ns": 30},
            {"id": 1, "attempt_ns": 10, "accept_ns": 20, "delivery_ns": 110},
            {"id": 2, "attempt_ns": 10, "reject_ns": 30},
            {"id": 3, "attempt_ns": 10, "accept_ns": 20, "failed_ns": 30},
            {"id": 4},
        ]
        result = reconcile(trace, rows)
        self.assertEqual(result["offered"], 5)
        self.assertEqual(result["completed"], 1)
        self.assertEqual(result["unfinished"], 1)
        self.assertEqual(result["failed"], 1)
        self.assertEqual(result["rejected"], 1)
        self.assertEqual(result["never_submitted"], 1)
        self.assertEqual(result["oldest_unfinished_age_ns"], 100)

    def test_rejects_missing_duplicate_or_impossible_rows(self):
        trace = generate("file", count=2, spacing_ns=0)
        with self.assertRaises(ValueError):
            reconcile(trace, [{"id": 0}])
        with self.assertRaises(ValueError):
            reconcile(trace, [{"id": 0}, {"id": 0}])
        with self.assertRaises(ValueError):
            reconcile(trace, [{"id": 0, "delivery_ns": 100}, {"id": 1}])
        with self.assertRaises(ValueError):
            reconcile(
                trace,
                [
                    {"id": 0, "attempt_ns": 10, "accept_ns": 20, "delivery_ns": 15},
                    {"id": 1},
                ],
            )

    def test_tcp_receive_can_precede_the_observed_send_return(self):
        trace = generate("tcp", count=1)
        result = reconcile(
            trace, [{"id": 0, "attempt_ns": 10, "accept_ns": 30, "delivery_ns": 20}]
        )
        self.assertEqual(result["completed"], 1)

    def test_native_boundaries_join_by_request_not_by_array_order(self):
        events = [
            {
                "stage": "read",
                "event": event,
                "logical_request": 5,
                "native_request": request,
                "ns": time,
            }
            for event, request, time in [
                ("native_result", 10, 30),
                ("native_committed", 11, 40),
                ("native_committed", 10, 20),
                ("native_result", 11, 60),
            ]
        ]
        self.assertEqual(sorted(native_delays(events, "read", 10, 70)), [10, 20])
        with self.assertRaises(ValueError):
            list(native_delays(events + events[:1], "read", 10, 70))
        with self.assertRaises(ValueError):
            list(native_delays(events[1:], "read", 10, 70))
