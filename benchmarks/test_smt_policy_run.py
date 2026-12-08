from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from smt_policy_run import ARM_ORDERS, evaluate, score_row, validate_design


class SmtPolicyRunTest(unittest.TestCase):
    def setUp(self):
        self.design = {
            "schema_version": 1,
            "placement": "siblings",
            "beneficial": False,
            "workload": "mixed+avx2-fma",
            "footprint_kib": 512,
            "steps": 120000,
            "seconds": 30,
            "seed_base": 10200,
            "repetitions": 24,
            "starvation_budget_ns": 10_000_000,
        }
        population = {
            "samples": 2000,
            "queue_nonempty_fraction": 0.999,
            "publication_to_retirement_ns": {"p99": 10000},
            "progress_diagnostics": {"longest_backlogged_retirement_gap_ns": 50000},
        }
        self.audit = {
            "policy": "adaptive",
            "placement_mode": "matrix-siblings",
            "mode": "saturation",
            "seconds": 30,
            "queue_saturation_observed": True,
            "cores": [
                {
                    "classes": {
                        "ts": population,
                        "ves": population | {"samples": 2600},
                    },
                    "usable_policy_windows": 12,
                }
            ],
        }

    def test_orders_balance_each_policy_position(self):
        validate_design(self.design)
        for column in zip(*ARM_ORDERS):
            self.assertEqual(
                sorted(column),
                ["adaptive", "adaptive", "fixed1", "fixed1", "fixed2", "fixed2"],
            )
        with self.assertRaisesRegex(ValueError, "complete policy order"):
            validate_design(self.design | {"repetitions": 23})

    def test_scoring_rows_require_native_saturation_and_controller_evidence(self):
        row, violations = score_row(self.audit, "adaptive", 0, "pinned", self.design)
        self.assertEqual(row["completed_units"], 4600)
        self.assertEqual(row["class_p99_ns"], {"ts": 10000, "ves": 10000})
        self.assertFalse(violations)
        with self.assertRaisesRegex(ValueError, "frozen saturated trial"):
            score_row(
                self.audit | {"mode": "smoke"}, "adaptive", 0, "pinned", self.design
            )
        self.audit["cores"][0]["usable_policy_windows"] = 0
        with self.assertRaisesRegex(ValueError, "usable controller"):
            score_row(self.audit, "adaptive", 0, "pinned", self.design)

    def test_throughput_cannot_overrule_adaptive_starvation_or_class_p99(self):
        metrics = {
            f"{metric}/adaptive/{ref}": {"bonferroni_ci95": [1.01, 1.02]}
            for metric in ("throughput", "p99/ts", "p99/ves")
            for ref in ("fixed1", "fixed2")
        }
        stats = {"contrasts": {"siblings": metrics}}
        with patch("smt_policy_run.analyze", return_value=stats):
            self.assertEqual(evaluate([], [], self.design)["status"], "PASS")
            violations = [{"policy": "adaptive", "gap_ns": 20_000_000}]
            self.assertEqual(evaluate([], violations, self.design)["status"], "FAIL")
            metrics["p99/ves/adaptive/fixed2"]["bonferroni_ci95"] = [1.11, 1.13]
            self.assertEqual(evaluate([], [], self.design)["status"], "FAIL")

    def test_open_loop_retains_failure_dispositions_and_verified_provenance(self):
        design = self.design | {
            "offered_per_core_per_second": 100,
            "deadline_config": {
                "adaptive_absolute_budget_percent": 1,
                "adaptive_vs_fixed1_margin_pp": 0.5,
            },
        }
        validate_design(design)
        population = {
            "warmup_offers": {"on_time": 500},
            "measurement_offers": {"on_time": 1484, "retirement_timeout": 16},
            "all_offer_p99_ns": None,
            "all_offer_p99_finite": False,
            "progress_diagnostics": {"longest_backlogged_retirement_gap_ns": None},
        }
        audit = self.audit | {
            "mode": "open-loop",
            "scope": "development-only",
            "release_score": None,
            "status": "unqualified",
            "queue_saturation_observed": False,
            "provenance_pins_matched": True,
            "cores": [
                {
                    "primary": 2,
                    "peer": 6,
                    "scheduled_offers": 4000,
                    "rejected": 0,
                    "overload": 0,
                    "missed": 0,
                    "classes": {"ts": population, "ves": population},
                }
            ],
        }
        row, violations = score_row(audit, "adaptive", 0, "pinned", design)
        self.assertIsNone(row["audit"]["cores"][0]["classes"]["ts"]["all_offer_p99_ns"])
        self.assertFalse(violations)
        with self.assertRaisesRegex(ValueError, "matched provenance"):
            score_row(
                audit | {"provenance_pins_matched": False},
                "adaptive",
                0,
                "pinned",
                design,
            )
        metrics = {"deadline_miss_percent/adaptive/ts": {"verdict": "FAIL"}}
        with patch(
            "smt_policy_run.analyze", return_value={"contrasts": {"siblings": metrics}}
        ) as analyzer:
            self.assertEqual(evaluate([row], [], design)["status"], "FAIL")
        self.assertEqual(
            analyzer.call_args.kwargs["deadline_config"], design["deadline_config"]
        )
        metrics.update(
            {
                name: {"verdict": "PASS"}
                for cls in ("ts", "ves")
                for name in (
                    f"deadline_miss_percent/adaptive/{cls}",
                    f"deadline_miss_pp/adaptive-fixed1/{cls}",
                    f"all_offer_p99/{cls}/2-6/adaptive/fixed1",
                )
            }
        )
        metrics["all_offer_p99/ves/2-6/adaptive/fixed2"] = {"verdict": "INCONCLUSIVE"}
        with patch(
            "smt_policy_run.analyze", return_value={"contrasts": {"siblings": metrics}}
        ):
            decision = evaluate([row], [], design)
        self.assertEqual(decision["status"], "PASS")
        self.assertNotIn(
            "all_offer_p99/ves/2-6/adaptive/fixed2", decision["adaptive_decisions"]
        )
        del metrics["deadline_miss_pp/adaptive-fixed1/ves"]
        with patch(
            "smt_policy_run.analyze", return_value={"contrasts": {"siblings": metrics}}
        ):
            self.assertEqual(evaluate([row], [], design)["status"], "INCONCLUSIVE")
