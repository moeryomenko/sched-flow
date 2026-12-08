import unittest

from integrated_arrivals import PROFILES, accounting, arrival_offsets, reshape


class IntegratedArrivalsTest(unittest.TestCase):
    def test_profiles_freeze_distinct_integer_geometry(self):
        results = [arrival_offsets(p, 32, 800) for p in PROFILES]
        self.assertEqual(len(set(map(tuple, results))), len(PROFILES))
        for offsets in results:
            self.assertEqual(offsets, sorted(offsets))
            self.assertEqual(len(offsets), 32)

    def test_ledger_reshaping_preserves_payload_and_deadline_slack(self):
        original = {
            "window_ns": 10,
            "offers": [
                {
                    "id": 0,
                    "kind": "ts",
                    "positions": [21],
                    "offer_ns": 0,
                    "deadline_ns": 3,
                },
                {
                    "id": 1,
                    "kind": "ves",
                    "positions": [5],
                    "offer_ns": 4,
                    "deadline_ns": 7,
                },
            ],
        }
        ledger = reshape(original, "burst", 4)
        self.assertEqual(
            ledger["offers"][1],
            original["offers"][1] | {"offer_ns": 0, "deadline_ns": 3},
        )
        self.assertEqual(original["offers"][1]["offer_ns"], 4)

    def test_unattempted_and_late_offers_stay_in_denominator(self):
        ledger = {
            "window_ns": 20,
            "offers": [
                {"id": 0, "offer_ns": 0, "deadline_ns": 12},
                {"id": 1, "offer_ns": 5, "deadline_ns": 15},
                {"id": 2, "offer_ns": 8, "deadline_ns": 18},
            ],
        }
        events = [
            {"id": 0, "attempt": 4, "end": 10},
            {"id": 1, "attempt": 7, "end": 25},
            {"id": 2},
        ]
        proof = accounting(
            ledger,
            events,
            completion_key="end",
            attempt_key="attempt",
            default_class="file",
        )["file"]
        self.assertEqual(proof["deadline_missed"], 2)
        self.assertEqual(proof["unattempted"], 1)
        self.assertEqual(proof["completed_after_cutoff"], 1)
        self.assertEqual(proof["arrival_to_completion_ns"]["median"], 10)
