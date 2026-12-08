from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from smt_matrix_run import ARMS, class_metrics, configuration, evaluate


class MatrixRunTest(unittest.TestCase):
    def test_orders_balance_every_arm_in_each_position(self):
        order = configuration(
            {
                "schema_version": 1,
                "workload": "scalar-integer+avx2-fma",
                "policy": "fixed2",
                "steps": 5000,
                "footprint_kib": 0,
                "seconds": 30,
                "seed_base": 29,
                "repetitions": 10,
                "starvation_budget_ns": 10_000_000,
            }
        )
        self.assertEqual(len(order), 10)
        for column in zip(*order):
            self.assertEqual(set(column), set(ARMS))
            self.assertTrue(all(column.count(arm) == 2 for arm in ARMS))

    def test_shared_gain_does_not_hide_per_class_starvation(self):
        block = {}
        for arm, classes in ARMS.items():
            block[arm] = {
                cls: (
                    *(
                        (1, 9)
                        if cls == "ves" and arm in ("separate", "isolated-ves-peer")
                        else (0, 8)
                    ),
                    {
                        "samples": 2000 if arm == "siblings" and cls == "ves" else 1200,
                        "publication_to_retirement_ns": {"p99": 100},
                        "progress_diagnostics": {
                            "longest_backlogged_retirement_gap_ns": (
                                1000 if arm == "siblings" and cls == "ts" else 10
                            )
                        },
                    },
                )
                for cls in classes
            }
        result = evaluate([block] * 10, 500)
        self.assertEqual(result["status"], "FAIL")
        sibling = result["placements"]["siblings"]
        self.assertEqual(sibling["aggregate_completion_throughput"]["status"], "pass")
        self.assertLess(
            sibling["jain_normalized_isolation_satisfaction_by_block"][0], 1
        )
        self.assertEqual(len(result["starvation_violations"]), 10)

        block["isolated-ves-peer"]["ves"] = block["isolated-ves"]["ves"]
        with self.assertRaisesRegex(ValueError, "placement differs"):
            evaluate([block], 500)

    def test_unsaturated_capture_cannot_be_scored(self):
        report = {
            "cores": [{"primary": 0, "peer": 8, "classes": {"ts": {}}}],
            "queue_saturation_observed": False,
        }
        with self.assertRaisesRegex(ValueError, "runnable backlog"):
            class_metrics(report, "isolated-ts")
