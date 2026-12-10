"""Tests for the PERF-OBS-01 paired experiment matrix."""

import copy
import random
import unittest
from argparse import Namespace
from unittest.mock import patch

from producer_matrix import (
    _metric,
    apply_schedule,
    comparison_arms,
    resolve_placement,
    runtime_outcome_audit,
    summarize_samples,
)
from cpu_workloads import classes
from producer_statistics import (
    bootstrap_mean_interval,
    nearest_rank_sorted,
)


class ProducerMatrixTest(unittest.TestCase):
    def setUp(self):
        self.fixture = {
            "version": 1,
            "split": "native-cpu-dev",
            "workload": "mixed",
            "window_ns": 100_000_000,
            "offers": [
                {
                    "id": index,
                    "offer_ns": index * 8_000_000,
                    "deadline_ns": index * 8_000_000 + 4_000_000,
                }
                for index in range(8)
            ],
        }

    def test_schedule_shapes_preserve_ids_deadlines_and_input(self):
        original = copy.deepcopy(self.fixture)
        expected = {
            "sparse": [
                0,
                8_000_000,
                16_000_000,
                24_000_000,
                32_000_000,
                40_000_000,
                48_000_000,
                56_000_000,
            ],
            "periodic": [
                0,
                1_000_000,
                2_000_000,
                3_000_000,
                4_000_000,
                5_000_000,
                6_000_000,
                7_000_000,
            ],
            "bursty": [
                0,
                100_000,
                200_000,
                300_000,
                8_000_000,
                8_100_000,
                8_200_000,
                8_300_000,
            ],
            "saturated": [0] * 8,
        }
        for schedule, offsets in expected.items():
            with self.subTest(schedule=schedule):
                result = apply_schedule(self.fixture, schedule)
                self.assertEqual(
                    [offer["offer_ns"] for offer in result["offers"]], offsets
                )
                self.assertEqual(
                    [offer["id"] for offer in result["offers"]], list(range(8))
                )
                self.assertEqual(
                    [
                        offer["deadline_ns"] - offer["offer_ns"]
                        for offer in result["offers"]
                    ],
                    [4_000_000] * 8,
                )
        self.assertEqual(self.fixture, original)

    def test_fixed_spacing_preserves_supplied_arrivals_and_deadlines(self):
        for index, offer in enumerate(self.fixture["offers"]):
            offer["offer_ns"] = index * 3_000_000
            offer["deadline_ns"] = offer["offer_ns"] + 2_000_000

        result = apply_schedule(self.fixture, "fixed-spacing")

        self.assertEqual(result["offers"], self.fixture["offers"])
        self.assertEqual(result["window_ns"], self.fixture["window_ns"])

    def test_nearest_rank_matches_producer_p99_definition(self):
        self.assertEqual(nearest_rank_sorted([1, 2, 3, 8], 0.50), 2)
        self.assertEqual(nearest_rank_sorted([1, 2, 3, 8], 0.99), 8)
        self.assertIsNone(nearest_rank_sorted([], 0.99))

    def test_bootstrap_interval_keeps_minimum_pair_count(self):
        values = [5] * 30
        self.assertEqual(bootstrap_mean_interval(values, random.Random(7)), [5, 5])
        self.assertIsNone(bootstrap_mean_interval(values[:-1], random.Random(7)))

    def test_tail_summary_keeps_small_sample_count_and_gate_fraction(self):
        result = summarize_samples([1, 2, 3, 251_000, 300_000])
        self.assertEqual(result["n"], 5)
        self.assertEqual(result["p50"], 3)
        self.assertEqual(result["p95"], 300_000)
        self.assertEqual(result["p99"], 300_000)
        self.assertEqual(result["p99_9"], 300_000)
        self.assertEqual(result["max"], 300_000)
        self.assertEqual(result["above_250us"], 0.4)

    def test_empty_tail_summary_is_explicit(self):
        self.assertEqual(
            summarize_samples([]),
            {
                "n": 0,
                "p50": None,
                "p95": None,
                "p99": None,
                "p99_9": None,
                "max": None,
                "above_250us": None,
            },
        )

    def test_runtime_outcome_audit_rejects_mismatched_pairs(self):
        result = runtime_outcome_audit(
            [
                {
                    "equal_outcome_counts": {
                        "submitted": True,
                        "accepted": True,
                        "rejected": True,
                        "completed": True,
                    }
                },
                {
                    "equal_outcome_counts": {
                        "submitted": True,
                        "accepted": False,
                        "rejected": False,
                        "completed": False,
                    }
                },
            ]
        )
        self.assertEqual(result["compared_pairs"], 2)
        self.assertEqual(result["equal_pairs"], 1)
        self.assertEqual(result["mismatched_pairs"], 1)
        self.assertEqual(result["mismatch_fields"]["accepted"], 1)
        self.assertEqual(result["mismatch_fields"]["completed"], 1)

    def test_equal_capacity_holds_the_same_sibling_for_both_arms(self):
        args = Namespace(
            placement="equal-capacity",
            load="none",
            cpu=0,
            producer_cpu=1,
            sibling_cpu=None,
        )
        selected = {
            "foreground_cpu": 0,
            "producer_cpu": 1,
            "sibling_cpu": 8,
        }
        with patch("cpu_workloads.topology", return_value=selected) as topology:
            self.assertEqual(resolve_placement(args), selected)
        self.assertEqual(args.load, "parked")
        topology.assert_called_once_with(0, 1, None, True)
        self.assertEqual(args.sibling_cpu, 8)

    def test_workload_classes_cover_ts_only_and_existing_mixes(self):
        self.assertEqual(classes("ts"), ("ts",))
        self.assertEqual(set(classes("mixed")), {"ts", "ves"})
        self.assertEqual(classes("chase"), ("ves",))

    def test_comparison_definitions_keep_control_and_candidate_identity(self):
        arms = comparison_arms("pacing", "hybrid", 25_000, None, "demand")
        self.assertEqual([arm[0] for arm in arms], ["candidate", "baseline"])
        self.assertEqual(arms[0][1], "hybrid")
        self.assertEqual(arms[0][4:], (None, "demand"))
        trace = comparison_arms("tracing", "clock-nanosleep", None, None, "demand")
        self.assertEqual([arm[0] for arm in trace], ["traced", "untraced"])
        slack = comparison_arms("timer-slack", "clock-nanosleep", None, None, "demand")
        self.assertEqual([arm[4] for arm in slack], [1, None])
        measurement = comparison_arms(
            "measurement", "clock-nanosleep", None, None, "demand"
        )
        self.assertEqual(
            [arm[0] for arm in measurement],
            ["timer-only", "descriptor-only", "full-runtime"],
        )

    def test_cpu_and_context_switch_sample_can_be_read_without_full_diagnostics(self):
        receipt = {
            "events": [{"id": 0, "offer_ns": 0, "submit_ns": 5, "finish_ns": 20}],
            "runtime_counts": {"rejected": 0, "accepted": 1, "delivered": 1},
            "resources": {"pre_serialization_cpu_ns": 30},
            "placement": {"producer": {"observed_migrations": 0}},
        }
        fixture = {"offers": [{"id": 0, "offer_ns": 0}]}
        result = _metric(
            receipt,
            fixture,
            "producer_diag_cpu_sample,100,150\n"
            "producer_diag_context_switches,2,1,5,3\n"
            "producer_diag_schedstat,10,20,2,110,220,7\n",
        )
        self.assertEqual(result["producer_thread_cpu_ns"], 50)
        self.assertEqual(result["context_switches"], 5)
        self.assertEqual(result["schedstat"]["runnable_ns"], 200)


if __name__ == "__main__":
    unittest.main()
