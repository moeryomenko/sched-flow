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
                    "rejection_code": 1,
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
            "resources": {
                "pre_serialization_cpu_ns": 10,
                "peak_process_rss_bytes": 4 * 1024**2,
                "resident_payload_capacity_bytes": (65536 + 3 * 32) * 4,
                "measurement_minor_faults": 0,
                "measurement_major_faults": 0,
            },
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
            ("unexpected", float("nan")),
        ):
            with self.subTest(field=field, value=value):
                self.run_data["work"] = work | {field: value}
                self.assert_rejected("work metadata")

    def test_payload_allocation_includes_every_output_slice(self):
        resources = self.run_data["resources"]
        for value in (0, (65536 + 32) * 4, True):
            with self.subTest(value=value):
                self.run_data["resources"] = resources | {
                    "resident_payload_capacity_bytes": value
                }
                self.assert_rejected("payload capacity")

    def test_native_resource_fields_are_finite_nonnegative_integers(self):
        resources = self.run_data["resources"]
        for field in (
            "pre_serialization_cpu_ns",
            "peak_process_rss_bytes",
            "measurement_minor_faults",
            "measurement_major_faults",
        ):
            for value in (
                -1000,
                True,
                1.5,
                "12",
                None,
                float("nan"),
                float("inf"),
                1 << 63,
            ):
                with self.subTest(field=field, value=value):
                    self.run_data["resources"] = resources | {field: value}
                    self.assert_rejected(field)
            with self.subTest(missing=field):
                self.run_data["resources"] = {
                    key: value for key, value in resources.items() if key != field
                }
                self.assert_rejected(field)
        self.run_data["resources"] = resources | {"unexpected": float("inf")}
        self.assert_rejected("unexpected native resource field")

    def test_zero_cpu_delta_yields_zero_cost_for_completed_work(self):
        self.run_data["resources"]["pre_serialization_cpu_ns"] = 0
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            json.loads(result.stdout)["resources"][
                "cpu_seconds_per_on_time_completion"
            ],
            0,
        )
        self.trace["offers"][0]["deadline_ns"] = 1
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIsNone(
            json.loads(result.stdout)["resources"]["cpu_seconds_per_on_time_completion"]
        )

    def test_only_rejected_attempts_have_an_allowed_rejection_code(self):
        first, rejected, last = self.run_data["events"]
        no_code = {
            key: value for key, value in rejected.items() if key != "rejection_code"
        }
        invalid_runs = [
            [first | {"rejection_code": 2}, rejected, last],
            [first, rejected, last | {"rejection_code": None}],
            [first, no_code, last],
            *(
                [first, rejected | {"rejection_code": code}, last]
                for code in (2, True, 10.0)
            ),
        ]
        for events in invalid_runs:
            with self.subTest(events=events):
                self.run_data["events"] = events
                self.assert_rejected("rejection code")

    def test_second_admission_cannot_precede_prior_callback(self):
        first, _, last = self.run_data["events"]
        first = first | {"finish_ns": 20}
        second = first | {
            "id": 1,
            "submit_ns": 12,
            "accept_ns": 18,
            "decision_ns": 22,
            "start_ns": 20,
            "end_ns": 20,
            "delivery_ns": 20,
            "finish_ns": 20,
        }
        self.run_data.update(
            events=[first, second, last],
            runtime_counts={"offered": 2, "accepted": 2, "rejected": 0, "delivered": 2},
        )
        self.run_data["work"]["verified_scans"] = 2
        self.assert_rejected("managed slot")
        for hidden_bound in (
            {"decision_ns": 19},
            {"start_ns": 19},
            {"end_ns": 19},
            {"delivery_ns": 19, "finish_ns": 19},
        ):
            with self.subTest(hidden_bound=hidden_bound):
                present = {
                    "id": 1,
                    "status": "completed",
                    "submit_ns": 12,
                    "decision_ns": 22,
                    "finish_ns": 21,
                }
                self.run_data["events"][1] = present | hidden_bound
                self.assert_rejected("managed slot")

    def test_lanes_that_never_fill_cannot_have_lost_records(self):
        for lane in ("submission", "cpu", "io"):
            with self.subTest(lane=lane):
                self.run_data.update(
                    lost_records=1,
                    trace_losses=dict.fromkeys(("submission", "cpu", "io"), 0)
                    | {lane: 1},
                )
                self.assert_rejected(f"{lane} trace loss")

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

    def test_callback_entry_does_not_prove_the_slot_is_free(self):
        accepted, rejected, _ = self.run_data["events"]
        rejected["rejection_code"] = 10
        self.assertEqual(self.evaluate().returncode, 0)
        accepted["finish_ns"] = 20
        rejected["rejection_code"] = 1
        self.assert_rejected("invalid timestamps or disposition")

    def test_contended_return_proves_release_until_another_acceptance(self):
        first, contended, _ = self.run_data["events"]
        first["finish_ns"] = 13
        frontier = {
            "id": 2,
            "status": "rejected",
            "rejection_code": 10,
            "submit_ns": 14,
            "reject_ns": 14,
            "decision_ns": 14,
        }
        self.run_data.update(
            events=[first, contended, frontier],
            runtime_counts={"offered": 3, "accepted": 1, "rejected": 2, "delivered": 1},
        )
        self.assert_rejected("frontier exhausted with no possible slot owner")

        # A new acceptance after contention can occupy the slot again.
        self.trace = generate(count=4, spacing_ns=0, window_ns=100, elements=32)
        self.run_data["events"] = [
            first,
            contended,
            first
            | {
                "id": 2,
                "submit_ns": 14,
                "accept_ns": 14,
                "decision_ns": 15,
                "start_ns": 15,
                "end_ns": 16,
                "delivery_ns": 17,
                "finish_ns": 18,
            },
            frontier | {"id": 3, "submit_ns": 15, "reject_ns": 17, "decision_ns": 18},
        ]
        self.run_data["runtime_counts"] = {
            "offered": 4,
            "accepted": 2,
            "rejected": 2,
            "delivered": 2,
        }
        self.run_data["resources"]["resident_payload_capacity_bytes"] = (
            65536 + 4 * 32
        ) * 4
        self.run_data["work"]["verified_scans"] = 2
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_deferred_capture_keeps_exact_lane_prefixes_including_hidden_events(self):
        self.trace = generate(count=19, spacing_ns=0, window_ns=140, elements=32)
        accepted = []
        for index in range(13):
            time = 10 * index
            row = {
                "id": index + 5 if index else 0,
                "status": "completed",
                "submit_ns": time,
                "decision_ns": time + 2,
                "finish_ns": time + 10,
            }
            if index < 7:
                row["accept_ns"] = time + 1
            if index < 8:
                row.update(start_ns=time + 3, end_ns=time + 4)
            if index < 10:
                row["delivery_ns"] = time + 5
            accepted.append(row)
        # Five distinct offers arrive while the first scan still holds the slot.
        rejected = [
            {
                "id": index,
                "status": "rejected",
                "rejection_code": 10,
                "submit_ns": index + 2,
                "decision_ns": index + 2,
                "reject_ns": index + 2,
            }
            for index in range(1, 6)
        ]
        self.run_data.update(
            events=[
                accepted[0],
                *rejected,
                *accepted[1:],
                {"id": 18, "status": "unsubmitted"},
            ],
            runtime_counts={
                "offered": 18,
                "accepted": 13,
                "rejected": 5,
                "delivered": 13,
            },
            trace_losses={"submission": 17, "cpu": 20, "io": 7},
            lost_records=44,
        )
        self.run_data["work"]["verified_scans"] = 13
        self.run_data["resources"]["resident_payload_capacity_bytes"] = (
            65536 + 19 * 32
        ) * 4
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)
        summary = json.loads(result.stdout)
        self.assertFalse(summary["capture_gate_pass"])
        self.assertEqual(summary["missing_trace_timestamps"], 19)
        self.assertEqual(summary["overall"]["never_submitted"], 1)
        self.assertEqual(summary["overall"]["rejected"], 5)

        self.run_data["deferred_trace_drain"] = False
        self.assert_rejected("per-attempt")
        self.run_data["deferred_trace_drain"] = None
        self.assert_rejected("invalid native scan trace drain setting")
        self.run_data["deferred_trace_drain"] = True
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), summary)

        # Preserve the totals while exchanging a retained and a lost stamp.
        del accepted[6]["accept_ns"]
        accepted[7]["accept_ns"] = 71
        self.assert_rejected("submission trace retention")

        # A contended return still proves release when reject_ns was lost.
        accepted[6]["accept_ns"] = 61
        del accepted[7]["accept_ns"]
        self.trace = generate(count=20, spacing_ns=0, window_ns=140, elements=32)
        contended = {
            "id": 18,
            "status": "rejected",
            "rejection_code": 1,
            "submit_ns": 130,
            "decision_ns": 132,
        }
        self.run_data["events"][-1:] = [contended, {"id": 19, "status": "unsubmitted"}]
        self.run_data["resources"]["resident_payload_capacity_bytes"] = (
            65536 + 20 * 32
        ) * 4
        self.run_data["runtime_counts"].update(offered=19, rejected=6)
        self.run_data["trace_losses"]["submission"] += 2
        self.run_data["lost_records"] += 2
        result = self.evaluate()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.run_data["events"][-1] = contended | {
            "id": 19,
            "rejection_code": 10,
            "submit_ns": 132,
            "decision_ns": 134,
        }
        self.run_data["runtime_counts"].update(offered=20, rejected=7)
        self.run_data["trace_losses"]["submission"] += 2
        self.run_data["lost_records"] += 2
        self.assert_rejected("frontier exhausted with no possible slot owner")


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
                "rejection_code": 1,
            },
            {
                "id": 2,
                "status": "completed",
                "submit_ns": 45,
                "decision_ns": 90,
                "accept_ns": 80,
                "start_ns": 85,
                "end_ns": 95,
                "delivery_ns": 101,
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
            "trace_losses": {"submission": 0, "cpu": 0, "io": 0},
            "lost_records": 0,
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
            "resources": {
                "pre_serialization_cpu_ns": 0,
                "peak_process_rss_bytes": 4 * 1024**2,
                "resident_payload_capacity_bytes": (65536 + 5 * 4096) * 4,
                "measurement_minor_faults": 0,
                "measurement_major_faults": 0,
            },
        }

    def test_unfinished_work_retains_scheduled_age_after_drain(self):
        self.assertEqual(validate_accounted_run(self.trace, self.run_data), 0)
        result = summarize(self.offers, self.events, 100, authoritative=True)
        self.assertEqual(result["offered"], 5)
        self.assertEqual(result["never_submitted"], 1)
        self.assertEqual(result["rejected"], 1)
        self.assertEqual(result["completed"], 1)
        self.assertEqual(result["unfinished"], 1)
        self.assertEqual(result["accepted_after_cutoff"], 1)
        self.assertEqual(result["unfinished_age_ns"]["max"], 90)
        self.assertEqual(result["queue_ns"]["max"], 5)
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
            [self.events[0] | {"finish_ns": 1 << 63}, *self.events[1:]],
            [*self.events[:4], self.events[4] | {"submit_ns": 101}],
        ):
            with self.subTest(events=events), self.assertRaises(ValueError):
                validate_accounted_run(self.trace, self.run_data | {"events": events})
