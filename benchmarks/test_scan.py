import unittest

from evaluate import read_json, summarize, validate_accounted_run
from scan import generate, native_input


class ScanInputTests(unittest.TestCase):
    def test_duplicate_json_members_cannot_overwrite_ledger_fields(self):
        with self.assertRaisesRegex(ValueError, "duplicate JSON member: id"):
            read_json('{"offers":[{"id":0,"id":1}]}')

    def test_seeded_ledger_is_reproducible_and_checked_before_replay(self):
        trace = generate(seed=19, count=4, spacing_ns=10, window_ns=50)
        self.assertEqual(trace, generate(19, 4, 10, 50))
        self.assertEqual([offer["id"] for offer in trace["offers"]], list(range(4)))
        self.assertEqual(
            [offer["offer_ns"] for offer in trace["offers"]], [0, 10, 20, 30]
        )
        self.assertNotEqual(trace["offers"], generate(20, 4, 10, 50)["offers"])
        self.assertTrue(native_input(trace).startswith("50 "))
        for field, value in (("id", 1), ("start_index", -1), ("offer_ns", 50)):
            with self.subTest(field=field):
                bad = trace | {
                    "offers": [
                        trace["offers"][0] | {field: value},
                        *trace["offers"][1:],
                    ]
                }
                with self.assertRaises(ValueError):
                    native_input(bad)


class AuthoritativeAccountingTests(unittest.TestCase):
    def setUp(self):
        self.offers = [
            {"id": index, "kind": "scan", "offer_ns": 10, "deadline_ns": 30}
            for index in range(5)
        ]
        self.events = [
            {
                "id": 0,
                "status": "completed",
                "submit_ns": 11,
                "decision_ns": 14,
                "accept_ns": 13,
                "start_ns": 15,
                "end_ns": 20,
                "delivery_ns": 21,
                "finish_ns": 22,
            },
            {
                "id": 1,
                "status": "rejected",
                "submit_ns": 40,
                "decision_ns": 45,
                "reject_ns": 44,
            },
            {
                "id": 2,
                "status": "completed",
                "submit_ns": 12,
                "decision_ns": 90,
                "finish_ns": 120,
            },
            {"id": 3, "status": "unsubmitted"},
            {
                "id": 4,
                "status": "completed",
                "submit_ns": 99,
                "decision_ns": 105,
                "accept_ns": 104,
                "start_ns": 107,
                "end_ns": 112,
                "delivery_ns": 116,
                "finish_ns": 118,
            },
        ]

    def test_trace_loss_does_not_turn_accepted_work_into_unsubmitted(self):
        self.assertEqual(validate_accounted_run(self.offers, self.events, 100, 4), 4)
        result = summarize(self.offers, self.events, 100, authoritative=True)
        self.assertEqual(result["offered"], 5)
        self.assertEqual(result["never_submitted"], 1)
        self.assertEqual(result["rejected"], 1)
        self.assertEqual(result["completed"], 1)
        self.assertEqual(result["unfinished"], 1)
        self.assertEqual(result["accepted_after_cutoff"], 1)
        self.assertEqual(result["unfinished_age_ns"]["max"], 90)
        self.assertEqual(result["queue_ns"]["max"], 2)
        self.assertEqual(result["service_ns"]["max"], 5)
        self.assertEqual(result["offer_to_finish_ns"]["max"], 12)
        self.assertEqual(result["all_offer_deadline_failures"], 4)

    def test_unobservable_cutoff_admission_is_reported_as_unknown(self):
        self.events[2]["decision_ns"] = 105
        result = summarize(self.offers, self.events, 100, authoritative=True)
        self.assertEqual(result["cutoff_admission_unknown"], 1)
        self.assertEqual(result["unfinished"], 0)
        self.assertIsNone(result["unfinished_age_ns"]["max"])

    def test_missing_duplicate_and_impossible_records_fail(self):
        for events, lost in (
            (self.events[:-1], 4),
            ([*self.events, self.events[0]], 4),
            (self.events, 3),
            ([self.events[0] | {"start_ns": 12}, *self.events[1:]], 4),
            ([self.events[0] | {"end_ns": 23}, *self.events[1:]], 4),
            ([self.events[0] | {"finish_ns": None}, *self.events[1:]], 4),
            (
                [*self.events[:3], self.events[3] | {"submit_ns": 101}, self.events[4]],
                4,
            ),
        ):
            with self.subTest(events=events, lost=lost), self.assertRaises(ValueError):
                validate_accounted_run(self.offers, events, 100, lost_records=lost)
