"""Deterministic checks for bounded native sample design and block accounting."""

import sys
import unittest
from copy import deepcopy
from io import BytesIO
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent / "sample-workloads"))
import sample_design
from sample_accounting import Latency, digest, match_pair, records
from native_blocks import normalize


class SampleDesignTests(unittest.TestCase):
    def test_p99_is_supported_in_each_planned_arm_without_pooling_repeats(self):
        sample_design.validate()
        designs = sample_design.designs()
        self.assertEqual(len(designs), 9)
        for case in designs.values():
            if case["status"] == "unsupported":
                self.assertTrue(case["reason"])
                continue
            for geometry in case["geometries"]:
                self.assertGreaterEqual(geometry["pairs"], 5)
                self.assertTrue(geometry["populations"])
                for population in geometry["populations"].values():
                    if "expected_per_arm" in population:
                        self.assertGreaterEqual(population["expected_per_arm"], 10_000)
                    else:
                        self.assertTrue(population["reason"])

    def test_deterministic_paired_block_seeds(self):
        blocks = tuple(sample_design.block_seeds(43, 2, 4))
        self.assertEqual(blocks, tuple(sample_design.block_seeds(43, 2, 4)))
        self.assertFalse(set(blocks) & set(sample_design.block_seeds(43, 3, 4)))

    def test_histogram_requires_completed_population_and_bounds_nearest_rank(self):
        latency = Latency()
        for value in range(9999):
            latency.add(value)
        self.assertIsNone(latency.report()["p99_ns"])
        latency.add(9999)
        lower, upper = latency.report()["p99_ns"]
        self.assertLessEqual(lower, 9899)
        self.assertGreaterEqual(upper, 9899)

    def test_cutoff_keeps_late_and_unsubmitted_work_separate(self):
        geometry, fixed, candidate = replay_fixture()
        summary = match_pair([fixed], [candidate], geometry, 43, 1, 1)
        result = summary["arms"]["fixed"]["classes"]["scan"]
        self.assertEqual(result["offered"], 4)
        self.assertEqual(result["completed"], 1)
        self.assertEqual(result["unfinished"], 1)
        self.assertEqual(result["oldest_accepted_unfinished_ns"], 90)
        self.assertEqual(result["settled_in_drain"], 1)
        self.assertEqual(result["deadline_failures"], 2)
        self.assertEqual(result["accepted_deadline_misses"], 1)
        self.assertEqual(result["never_submitted"], 1)
        self.assertEqual(summary["status"], "inconclusive")

    def test_invalid_block_and_discontinuity_cannot_be_dropped(self):
        geometry, fixed, candidate = replay_fixture()
        candidate["status"] = "trace-loss"
        report = match_pair([fixed], [candidate], geometry, 43, 1, 1)
        self.assertEqual(report["arms"]["candidate"]["problems"]["trace-loss"], 1)
        candidate["block"] = 1
        with self.assertRaisesRegex(ValueError, "discontinuity"):
            match_pair([fixed], [candidate], geometry, 43, 1, 1)
        with self.assertRaises(ValueError):
            match_pair([fixed], [], geometry, 43, 1, 1)
        with self.assertRaisesRegex(ValueError, "partial"):
            list(records(BytesIO(b'{"block": 0}')))

    def test_cancel_effect_is_not_relabelled_as_a_stop(self):
        trace = {
            "offers": [
                {"id": 0, "kind": "target", "target_phase": "committed"},
                {"id": 1, "kind": "target", "target_phase": "queued"},
            ]
        }
        raw = {
            "events": [
                {
                    "id": index,
                    "status": "accepted",
                    "submit_ns": 10,
                    "accept_ns": 11,
                    "finish_ns": 20,
                }
                for index in range(2)
            ],
            "stops": [
                {
                    "id": index,
                    "phase": phase,
                    "file_closed": True,
                    "stop_ns": 12,
                    "payload_returned_ns": 21,
                    "confirmed_bytes": effect,
                    "observed_written_bytes": effect,
                    "outcome_code": outcome,
                }
                for index, (phase, effect, outcome) in enumerate(
                    (("committed", 64, 0), ("queued", 0, 2))
                )
            ],
        }
        completed, stopped = normalize("cancel", trace, raw)
        self.assertEqual(
            (completed["outcome"], completed["confirmed_effect_bytes"]),
            ("completed", 64),
        )
        self.assertEqual(
            (stopped["outcome"], stopped["confirmed_effect_bytes"]), ("stopped", 0)
        )
        raw["stops"][0]["observed_written_bytes"] = 32
        with self.assertRaisesRegex(ValueError, "effect"):
            normalize("cancel", trace, raw)


def replay_fixture():
    geometry = sample_design.geometry("scan", "nominal", "warm", "fits-llc")
    ledger = {
        "window_ns": 100,
        "offers": [
            {"id": pos, "offer_ns": pos * 10, "deadline_ns": deadline}
            for pos, deadline in enumerate((20, 45, 120, 55))
        ],
    }
    fixed = {
        "fixture": "scan",
        "load": "nominal",
        "pair": 1,
        "block": 0,
        "order": ["candidate", "fixed"],
        "arm": "fixed",
        "seed": next(sample_design.block_seeds(43, 1, 1)),
        "status": "captured",
        "binary_sha256": "a" * 64,
        "ledger": ledger,
        "ledger_sha256": digest(ledger),
        "control": {"cache": "warm", "working_set": "fits-llc"},
        "rows": [
            dict(
                id=index,
                population="scan",
                outcome=outcome,
                submit=submit,
                accept=accept,
                terminal=terminal,
            )
            for index, (outcome, submit, accept, terminal) in enumerate(
                (
                    ("completed", 1, 2, 20),
                    ("completed", 11, 12, 150),
                    ("rejected", 21, None, 25),
                    ("unsubmitted", None, None, None),
                )
            )
        ],
    }
    return geometry, fixed, deepcopy(fixed) | {"arm": "candidate"}


if __name__ == "__main__":
    unittest.main()
