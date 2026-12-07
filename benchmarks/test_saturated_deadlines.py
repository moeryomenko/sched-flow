"""Prospective paired open-loop deadline endpoints."""

import copy
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
import saturated_stats
from test_saturated_stats import trials as saturation_trials


BUDGETS = {"adaptive_absolute_budget_percent": 1.0, "adaptive_vs_fixed1_margin_pp": 0.5}
P99 = "all_offer_p99/ts/0-8/adaptive/fixed1"


def endpoint(misses, latency):
    on_time = 3000 - misses
    return {
        "warmup_offers": {"on_time": 1000},
        "measurement_offers": {"on_time": on_time, "retirement_timeout": misses},
        "all_offer_p99_finite": on_time >= 2970,
        "all_offer_p99_ns": latency if on_time >= 2970 else None,
    }


def open_trials(count=20, adaptive_misses=30, fixed_misses=15):
    return [
        {
            "scenario": "open-compute",
            "block": block,
            "config_digest": f"seed-{block}",
            "schedule": {
                "offered_per_core_per_second": 100,
                "warmup_seconds": 10,
                "ves_percent": 0,
            },
            "audit": {
                "scope": "development-only",
                "release_score": None,
                "status": "unqualified",
                "mode": "open-loop",
                "provenance_pins_matched": True,
                "policy": policy,
                "seconds": 30,
                "cores": [
                    {
                        "primary": 0,
                        "peer": 8,
                        "scheduled_offers": 4000,
                        "rejected": 0,
                        "overload": 0,
                        "missed": 0,
                        "classes": {"ts": endpoint(misses, latency)},
                    }
                ],
            },
        }
        for block in range(count)
        for policy, misses, latency in (
            ("fixed1", fixed_misses, 1000),
            ("fixed2", 0, 900),
            ("adaptive", adaptive_misses, 1100),
        )
    ]


def metrics(rows):
    return saturated_stats.analyze(rows, deadline_config=BUDGETS)["contrasts"][
        "open-compute"
    ]


class DeadlineTests(unittest.TestCase):
    def test_deadline_and_p99_share_family_with_saturation(self):
        rows = [*open_trials(), *saturation_trials()]
        report = saturated_stats.analyze(rows, deadline_config=BUDGETS)
        self.assertEqual(report["family_size"], 11)
        self.assertEqual(report["scope"], "development-only")
        self.assertIsNone(report["release_score"])
        self.assertEqual(report["mode"], "exploratory")
        open_metrics = report["contrasts"]["open-compute"]
        for name, effect in (
            ("deadline_miss_percent/adaptive/ts", 1.0),
            ("deadline_miss_pp/adaptive-fixed1/ts", 0.5),
        ):
            self.assertEqual(open_metrics[name]["bonferroni_ci95"], [effect, effect])
            self.assertEqual(open_metrics[name]["verdict"], "PASS")
        self.assertAlmostEqual(open_metrics[P99]["ratio"], 1.10)
        self.assertEqual(open_metrics[P99]["verdict"], "PASS")
        adaptive = report["open_loop_evidence"]["open-compute"][0]["arms"]["adaptive"][
            "0-8"
        ]["ts"]
        self.assertEqual(adaptive["dispositions"]["retirement_timeout"], 30)
        random.Random(7).shuffle(rows)
        self.assertEqual(saturated_stats.analyze(rows, deadline_config=BUDGETS), report)

    def test_nonfinite_reference_keeps_all_paired_finiteness_categories(self):
        rows = open_trials()
        for row in rows:
            if row["block"] % 4 in (
                (1, 3) if row["audit"]["policy"] == "fixed1" else (2, 3)
            ):
                if row["audit"]["policy"] != "fixed2":
                    row["audit"]["cores"][0]["classes"]["ts"] = endpoint(31, 1000)
        contrast = metrics(rows)[P99]
        self.assertEqual(set(contrast["paired_finiteness"].values()), {5})
        self.assertIsNone(contrast["ratio"])
        self.assertIsNone(contrast["bonferroni_ci95"])
        self.assertEqual(contrast["verdict"], "INCONCLUSIVE")

    def test_nonfinite_candidate_with_finite_reference(self):
        observed = metrics(open_trials(adaptive_misses=31))
        p99 = observed[P99]
        self.assertEqual(p99["ratio"], "infinity")
        self.assertEqual(p99["bonferroni_ci95"], ["infinity", "infinity"])
        self.assertEqual(p99["verdict"], "FAIL")
        self.assertEqual(
            observed["deadline_miss_percent/adaptive/ts"]["verdict"], "FAIL"
        )
        self.assertEqual(
            observed["deadline_miss_pp/adaptive-fixed1/ts"]["verdict"], "FAIL"
        )

    def test_threshold_crossing_is_inconclusive(self):
        rows = open_trials(adaptive_misses=0)
        rows[2]["audit"]["cores"][0]["classes"]["ts"] = endpoint(31, 1000)
        observed = metrics(rows)[P99]
        self.assertEqual(observed["ratio"], "infinity")
        self.assertEqual(observed["bonferroni_ci95"][0], 1.10)
        self.assertEqual(observed["bonferroni_ci95"][1], "infinity")
        self.assertEqual(observed["verdict"], "INCONCLUSIVE")

    def test_reconciles_every_loss_item(self):
        rows = open_trials()
        for row in rows:
            if row["audit"]["policy"] == "adaptive":
                core = row["audit"]["cores"][0]
                core.update(rejected=4, overload=5, missed=13)
                core["classes"]["ts"]["measurement_offers"].update(
                    retirement_timeout=8,
                    publication_rejected=4,
                    backlog_rejected=5,
                    admission_timeout=6,
                    cutoff=7,
                )
        self.assertEqual(
            metrics(rows)["deadline_miss_percent/adaptive/ts"]["estimate"], 1.0
        )

    def test_rejects_bad_schema_and_unmatched_populations(self):
        rows = open_trials()
        for invalid in (
            [],
            rows[:-1],
            [*rows, rows[0]],
            open_trials(19),
            saturation_trials(),
        ):
            with self.subTest(count=len(invalid)), self.assertRaises(ValueError):
                metrics(invalid)
        for key, value in (
            ("provenance_pins_matched", False),
            ("mode", "saturation"),
            ("seconds", 29),
            ("release_score", 1),
            ("status", "smoke"),
        ):
            invalid = copy.deepcopy(rows)
            invalid[0]["audit"][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                metrics(invalid)
        for key, value in (
            ("all_offer_p99_finite", False),
            ("all_offer_p99_ns", None),
            ("all_offer_p99_ns", 10_000_001),
            ("measurement_offers", {"on_time": 2999}),
            ("measurement_offers", {"on_time": 2999, "retirement_timeout": True}),
            ("measurement_offers", {"on_time": 2999, "unknown": 1}),
            ("measurement_offers", {"on_time": 3001, "retirement_timeout": -1}),
        ):
            invalid = copy.deepcopy(rows)
            invalid[0]["audit"]["cores"][0]["classes"]["ts"][key] = value
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                metrics(invalid)
        invalid = copy.deepcopy(rows)
        invalid[0]["schedule"]["ves_percent"] = 25
        with self.assertRaises(ValueError):
            metrics(invalid)
        invalid = copy.deepcopy(rows)
        for row in invalid[:3]:
            row["audit"]["cores"][0]["peer"] = 7
        with self.assertRaisesRegex(ValueError, "changed across blocks"):
            metrics(invalid)

    def test_per_class_denominators_include_every_core(self):
        rows = open_trials()
        for row in rows:
            row["schedule"]["ves_percent"] = 25
            core = row["audit"]["cores"][0]
            second = copy.deepcopy(core)
            second.update(primary=1, peer=9)
            row["audit"]["cores"].append(second)
            for item in (core, second):
                item["classes"] = {
                    "ts": {
                        "warmup_offers": {"on_time": 750},
                        "measurement_offers": {"on_time": 2250},
                        "all_offer_p99_finite": True,
                        "all_offer_p99_ns": 2000,
                    },
                    "ves": {
                        "warmup_offers": {"on_time": 250},
                        "measurement_offers": {"on_time": 750},
                        "all_offer_p99_finite": True,
                        "all_offer_p99_ns": 3000,
                    },
                }
            if row["audit"]["policy"] == "adaptive":
                second["classes"]["ves"]["measurement_offers"].update(
                    on_time=744, cutoff=6
                )
                second["missed"] = 6
        observed = metrics(rows)
        self.assertEqual(
            observed["deadline_miss_percent/adaptive/ves"]["estimate"], 0.4
        )
        self.assertEqual(observed["deadline_miss_percent/adaptive/ts"]["estimate"], 0)
        self.assertEqual(observed["all_offer_p99/ves/1-9/adaptive/fixed1"]["ratio"], 1)

    def test_deadline_opt_in_and_cli(self):
        rows = open_trials()
        with self.assertRaises(ValueError):
            saturated_stats.analyze(rows)
        for bad in (
            {},
            {**BUDGETS, "adaptive_absolute_budget_percent": True},
            {**BUDGETS, "adaptive_vs_fixed1_margin_pp": float("inf")},
        ):
            with self.assertRaises(ValueError):
                saturated_stats.analyze(rows, deadline_config=bad)
        with tempfile.TemporaryDirectory() as directory:
            inputs = Path(directory) / "rows.jsonl"
            inputs.write_text("".join(json.dumps(row) + "\n" for row in rows))
            config = Path(directory) / "deadline.json"
            config.write_text(json.dumps(BUDGETS))
            command = [
                sys.executable,
                "-B",
                saturated_stats.__file__,
                str(inputs),
                "--deadline-config",
                str(config),
            ]
            process = subprocess.run(
                command, capture_output=True, text=True, check=True
            )
            self.assertIsNone(json.loads(process.stdout)["release_score"])
            config.write_text("null")
            process = subprocess.run(
                command, capture_output=True, text=True, check=False
            )
            self.assertEqual(process.returncode, 2)
            result = json.loads(process.stdout)
            self.assertEqual(result["scope"], "development-only")
            self.assertIsNone(result["release_score"])
            self.assertNotIn("contrasts", result)


if __name__ == "__main__":
    unittest.main()
