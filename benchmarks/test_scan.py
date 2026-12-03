import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from evaluate import read_json, summarize, validate_accounted_run
from scan import generate, native_input


class NativeScorerTests(unittest.TestCase):
    def setUp(self):
        self.trace = generate(count=3, spacing_ns=0, window_ns=100, elements=32)
        self.run_data = {
            "accounting": "authoritative-v1",
            "events": [
                {
                    "id": 0,
                    "status": "completed",
                    "submit_ns": 10,
                    "accept_ns": 10,
                    "decision_ns": 12,
                    "start_ns": 12,
                    "end_ns": 12,
                    "delivery_ns": 12,
                    "finish_ns": 12,
                },
                {
                    "id": 1,
                    "status": "rejected",
                    "submit_ns": 12,
                    "reject_ns": 13,
                    "decision_ns": 14,
                },
                {"id": 2, "status": "unsubmitted"},
            ],
            "runtime_counts": {
                "offered": 2,
                "accepted": 1,
                "rejected": 1,
                "delivered": 1,
            },
            "work": {
                "kind": "split-avx2-affine-f32",
                "scale": 2,
                "bias": 1,
                "verified_scans": 1,
                "bytes_read_per_scan": 128,
                "bytes_written_per_scan": 128,
            },
            "lost_records": 0,
            "trace_losses": {"submission": 0, "cpu": 0, "io": 0},
            "resources": {"pre_serialization_cpu_ns": 10},
        }

    def evaluate(self):
        with tempfile.TemporaryDirectory() as output:
            trace = Path(output) / "trace.json"
            run = Path(output) / "run.json"
            data = json.dumps(self.trace).encode()
            trace.write_bytes(data)
            run.write_text(
                json.dumps(
                    self.run_data
                    | {
                        "trace_sha256": hashlib.sha256(data).hexdigest(),
                    }
                )
            )
            return subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(Path(__file__).with_name("evaluate.py")),
                    trace,
                    run,
                ],
                capture_output=True,
                text=True,
                timeout=5,
            )

    def assert_rejected(self, diagnostic):
        result = self.evaluate()
        self.assertEqual(result.returncode, 2, result)
        self.assertFalse(result.stdout)
        self.assertIn(diagnostic, result.stderr)

    def test_scorer_rejects_contradictory_work(self):
        work = self.run_data["work"]
        for field, value in (
            ("verified_scans", 0),
            ("verified_scans", True),
            ("bytes_read_per_scan", 0),
            ("bytes_written_per_scan", 0),
            ("kind", "other"),
            ("scale", 1),
            ("bias", True),
        ):
            with self.subTest(field=field, value=value):
                self.run_data["work"] = work | {field: value}
                self.assert_rejected("work metadata")

    def test_scorer_and_replay_reject_the_same_unreplayable_ledgers(self):
        trace = self.trace
        for fields in (
            {"offers": []},
            {"version": True},
            {"repeat": False},
            {"seed": -1},
            {"buffer_elements": 31},
            {"elements": 0},
            {"window_ns": 5_000_000_001},
            {
                "offers": [
                    trace["offers"][0] | {"start_index": -1},
                    *trace["offers"][1:],
                ]
            },
            {"offers": [trace["offers"][0] | {"kind": "chase"}, *trace["offers"][1:]]},
        ):
            with self.subTest(fields=fields):
                self.trace = trace | fields
                with self.assertRaises(ValueError) as error:
                    native_input(self.trace)
                self.assert_rejected(str(error.exception))

    def test_missing_telemetry_requires_loss_on_the_emitting_lane(self):
        for index, field, lane, other_lane in (
            (0, "accept_ns", "submission", "cpu"),
            (0, "start_ns", "cpu", "io"),
            (0, "end_ns", "cpu", "submission"),
            (0, "delivery_ns", "io", "cpu"),
            (1, "reject_ns", "submission", "io"),
        ):
            with self.subTest(field=field):
                event = self.run_data["events"][index]
                timestamp = event.pop(field)
                self.run_data["lost_records"] = 1
                losses = dict.fromkeys(("submission", "cpu", "io"), 0)
                self.run_data["trace_losses"] = losses | {lane: 1}
                result = self.evaluate()
                self.assertEqual(result.returncode, 0, result.stderr)
                summary = json.loads(result.stdout)
                self.assertFalse(summary["capture_gate_pass"])
                self.assertEqual(summary["missing_trace_timestamps"], 1)
                self.assertEqual(summary["overall"]["never_submitted"], 1)
                self.run_data["trace_losses"] = losses | {other_lane: 1}
                self.assert_rejected(f"{lane} trace loss")
                event[field] = timestamp

    def test_loss_on_another_lane_cannot_make_up_a_shortfall(self):
        event = self.run_data["events"][0]
        del event["start_ns"], event["end_ns"]
        self.run_data.update(
            lost_records=2, trace_losses={"submission": 0, "cpu": 1, "io": 1}
        )
        self.assert_rejected("cpu trace loss")

    def test_scorer_rejects_nonprefix_and_overlapping_attempts(self):
        first, second, last = self.run_data["events"]
        for events, complaint in (
            (
                [first, last | {"id": 1}, second | {"id": 2}],
                "submitted after an unsubmitted offer",
            ),
            ([first, second | {"submit_ns": 11}, last], "overlapping submission"),
        ):
            with self.subTest(complaint=complaint):
                self.run_data["events"] = events
                self.assert_rejected(complaint)

    def test_equal_timestamps_and_final_decision_after_cutoff_are_valid(self):
        self.run_data["events"][1].update(reject_ns=100, decision_ns=101)
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)
        summary = json.loads(result.stdout)
        self.assertEqual(summary["overall"]["rejected"], 1)
        self.assertEqual(summary["overall"]["never_submitted"], 1)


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
        self.trace = generate(count=5, spacing_ns=0, window_ns=100)
        self.offers = self.trace["offers"]
        for offer in self.offers:
            offer.update(offer_ns=10, deadline_ns=30)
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
                "submit_ns": 45,
                "decision_ns": 90,
                "finish_ns": 103,
            },
            {
                "id": 3,
                "status": "completed",
                "submit_ns": 99,
                "decision_ns": 105,
                "accept_ns": 104,
                "start_ns": 107,
                "end_ns": 112,
                "delivery_ns": 116,
                "finish_ns": 118,
            },
            {"id": 4, "status": "unsubmitted"},
        ]
        self.run_data = {
            "events": self.events,
            "trace_losses": {"submission": 1, "cpu": 2, "io": 1},
            "lost_records": 4,
            "runtime_counts": {
                "offered": 4,
                "accepted": 3,
                "rejected": 1,
                "delivered": 3,
            },
            "work": {
                "kind": "split-avx2-affine-f32",
                "scale": 2,
                "bias": 1,
                "verified_scans": 3,
                "bytes_read_per_scan": 16384,
                "bytes_written_per_scan": 16384,
            },
        }

    def test_trace_loss_does_not_turn_accepted_work_into_unsubmitted(self):
        self.assertEqual(validate_accounted_run(self.trace, self.run_data), 4)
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
        events = [
            *self.events[:3],
            {
                key: value
                for key, value in self.events[3].items()
                if key not in {"accept_ns", "start_ns", "end_ns", "delivery_ns"}
            },
            self.events[4],
        ]
        self.assertEqual(
            validate_accounted_run(
                self.trace,
                self.run_data
                | {
                    "events": events,
                    "trace_losses": {"submission": 2, "cpu": 4, "io": 2},
                    "lost_records": 8,
                },
            ),
            8,
        )
        result = summarize(self.offers, events, 100, authoritative=True)
        self.assertEqual(result["cutoff_admission_unknown"], 1)
        self.assertEqual(result["unfinished"], 1)
        self.assertEqual(result["unfinished_age_ns"]["max"], 90)

    def test_missing_duplicate_and_impossible_records_fail(self):
        for events in (
            self.events[:-1],
            [*self.events, self.events[0]],
            [self.events[0] | {"start_ns": 12}, *self.events[1:]],
            [self.events[0] | {"end_ns": 23}, *self.events[1:]],
            [self.events[0] | {"finish_ns": None}, *self.events[1:]],
            [*self.events[:4], self.events[4] | {"submit_ns": 101}],
        ):
            with self.subTest(events=events), self.assertRaises(ValueError):
                validate_accounted_run(self.trace, self.run_data | {"events": events})
