"""Synthetic trials for the development-only SMT paired analyzer."""

import copy
from pathlib import Path
import random
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
import saturated_stats


def trials(count=20):
    return [
        dict(
            scenario="compute",
            block=block,
            policy=policy,
            config_digest=f"seed-{block}",
            status="valid",
            queue_nonempty_fraction=1,
            trace_loss=0,
            errors=0,
            seconds=30,
            completed_units=rate * 30,
            class_p99_ns={"ts": latency},
        )
        for block in range(count)
        for policy, rate, latency in (
            ("fixed1", 100, 1000),
            ("fixed2", 125, 1000),
            ("adaptive", 120, 1100),
        )
    ]


class SaturatedStatsTest(unittest.TestCase):
    def test_paired_ratios_and_shuffled_input(self):
        rows = trials()
        result = saturated_stats.analyze(rows)
        self.assertEqual(result["scope"], "development-only")
        self.assertIsNone(result["release_score"])
        self.assertEqual(result["mode"], "exploratory")
        effects = result["contrasts"]["compute"]
        for key, expected in {
            "throughput/adaptive/fixed1": 1.20,
            "throughput/adaptive/fixed2": 0.96,
            "throughput/fixed2/fixed1": 1.25,
            "p99/ts/adaptive/fixed1": 1.10,
        }.items():
            self.assertAlmostEqual(effects[key]["ratio"], expected)
            for endpoint in effects[key]["bonferroni_ci95"]:
                self.assertAlmostEqual(endpoint, expected)
        random.Random(17).shuffle(rows)
        self.assertEqual(saturated_stats.analyze(rows), result)

    def test_rejects_empty_incomplete_and_duplicate_evidence(self):
        rows = trials()
        for candidate in ([], rows[:-1], [*rows, rows[0]], trials(19)):
            with self.subTest(count=len(candidate)), self.assertRaises(ValueError):
                saturated_stats.analyze(candidate)

    def test_rejects_invalid_trial_values(self):
        for key, value in (
            ("config_digest", "unmatched"),
            ("completed_units", 0),
            ("completed_units", -1),
            ("completed_units", float("nan")),
            ("completed_units", float("inf")),
            ("completed_units", True),
            ("seconds", 29),
            ("seconds", 121),
            ("queue_nonempty_fraction", 0.98),
            ("queue_nonempty_fraction", True),
            ("trace_loss", 1),
            ("trace_loss", False),
            ("errors", 1),
            ("status", "invalid"),
            ("block", True),
            ("policy", "other"),
            ("class_p99_ns", {"ves": 100}),
        ):
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                rows = trials()
                rows[0][key] = value
                saturated_stats.analyze(rows)

    def test_rejects_malformed_records(self):
        for record in ("", "{}", "{", '{"n":NaN}', '{"n":1,"n":2}', "null", "[]"):
            with self.subTest(record=record), self.assertRaises(ValueError):
                saturated_stats.analyze(saturated_stats.read_rows([record]))
        rows = copy.deepcopy(trials())
        del rows[0]["status"]
        with self.assertRaises(ValueError):
            saturated_stats.analyze(rows)


if __name__ == "__main__":
    unittest.main()
