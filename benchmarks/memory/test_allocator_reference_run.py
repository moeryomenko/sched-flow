import json
import os
import unittest
from fractions import Fraction
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from reference_run import (
    capture,
    expected_tasks,
    expected_vector,
    expected_work,
    setup,
    verify,
)


class AllocatorReferenceTests(unittest.TestCase):
    def test_only_ring_allocator_capture_adds_a_free_mode_argument(self):
        with (
            TemporaryDirectory() as output,
            patch("reference_run.bind", side_effect=lambda path, _: path),
            patch("reference_run.stable_environment", return_value={}),
            patch("reference_run.launch") as launch,
            patch("reference_run.verify", return_value=Fraction(1)),
        ):

            def write_receipt(argv, stdout, stderr, timeout):
                stdout.write_text("{}")
                return 0

            launch.side_effect = write_receipt
            for component, mode in (
                ("scheduler", "local"),
                ("vector", "local"),
                ("allocator", "local"),
                ("allocator", "ring"),
            ):
                with self.subTest(component=component, mode=mode):
                    capture(
                        SimpleNamespace(out=Path(output)),
                        {"cpus": [2, 3], "rounds": 20, "free_mode": mode},
                        {
                            component: "sched-flow",
                            "path": "test-binary",
                            "sha256": "pin",
                        },
                        29,
                        f"{component}-{mode}",
                        {"environment": {}, "captures": []},
                    )
                    argv = ["test-binary", "20", "29", "2", "2,3"]
                    if mode == "ring":
                        argv.append("ring")
                    self.assertEqual(launch.call_args.args[0], argv)

    def test_nonallocator_designs_keep_the_existing_round_limit_and_free_mode(self):
        for component, reference in (("scheduler", "onetbb"), ("vector", "highway")):
            config = {
                "schema_version": 1,
                "component": component,
                "rounds": 10_000,
                "workers": 2,
                "seed": 29,
                "repetitions": 6,
                "arms": [
                    {component: "sched-flow", "version": "installed-package"},
                    {component: reference, "version": "pinned", "library": {}},
                ],
            }
            with (
                self.subTest(component=component),
                patch(
                    "reference_run.effective_placement", return_value=([2, 3], [], {})
                ),
            ):
                self.assertEqual(
                    setup(json.dumps(config).encode(), {})["rounds"], 10_000
                )
                for overrides, error in (
                    ({"rounds": 10_001}, "invalid bounded"),
                    ({"free_mode": "ring"}, "invalid allocator free mode"),
                ):
                    with self.assertRaisesRegex(ValueError, error):
                        setup(json.dumps(config | overrides).encode(), {})

    def test_receipt_requires_same_work_and_worker_placement(self):
        cpu = min(os.sched_getaffinity(0))
        arm = {"allocator": "sched-flow", "version": "installed-package"}
        row = {
            "schema_version": 1,
            "allocator": "sched-flow",
            "allocator_version": "installed-package",
            "free_mode": "local",
            "rounds": 2,
            "seed": 29,
            "wall_ns": 10,
            "process_cpu_ns": 8,
            "peak_rss_kb": 4096,
            "resident_kb": 2048,
            "latency_sample_interval": 1024,
            "latency_sample_count": 2,
            "allocation_p99_ns": 40,
            "deallocation_p99_ns": 32,
            "workers": [expected_work(0, 2, 29)],
            "thread_placement": [
                {
                    "initial_cpu": cpu,
                    "final_cpu": cpu,
                    "affinity_verified": 1,
                    "observed_migrations": 0,
                    "samples": 2,
                }
            ],
        }
        self.assertEqual(verify(row, arm, [cpu], 2, 29).numerator, 32)
        row["workers"][0]["witness"] += 1
        with self.assertRaisesRegex(ValueError, "payload witness"):
            verify(row, arm, [cpu], 2, 29)

    def test_ring_free_receipt_matches_each_previous_worker(self):
        cpus = [2, 3, 4, 5]
        rounds = 2
        seed = 29
        row = {
            "schema_version": 1,
            "allocator": "sched-flow",
            "allocator_version": "installed-package",
            "free_mode": "ring",
            "rounds": rounds,
            "seed": seed,
            "wall_ns": 1,
            "process_cpu_ns": 8,
            "peak_rss_kb": 4096,
            "resident_kb": 2048,
            "latency_sample_interval": 1024,
            "latency_sample_count": 8,
            "allocation_p99_ns": 40,
            "deallocation_p99_ns": 32,
            "workers": [
                expected_work((worker - 1) % len(cpus), rounds, seed)
                for worker in range(len(cpus))
            ],
            "thread_placement": [
                {
                    "initial_cpu": cpu,
                    "final_cpu": cpu,
                    "affinity_verified": 1,
                    "observed_migrations": 0,
                    "samples": 2,
                }
                for cpu in cpus
            ],
        }
        arm = {"allocator": "sched-flow", "version": "installed-package"}
        result = verify(row, arm, cpus, rounds, seed, "ring")
        self.assertEqual(result.numerator, len(cpus) * rounds * 32)

        row["workers"][0]["witness"] += 1
        with self.assertRaisesRegex(ValueError, "payload witness"):
            verify(row, arm, cpus, rounds, seed, "ring")

    def test_workload_changes_by_worker_and_seed(self):
        baseline = expected_work(0, 128, 29)
        self.assertEqual(baseline["operations"], 4096)
        self.assertEqual(baseline["requested_bytes"], 3720144)
        self.assertEqual(baseline["witness"], 1037888)
        self.assertNotEqual(baseline, expected_work(1, 128, 29))
        self.assertNotEqual(baseline, expected_work(0, 128, 30))

    def test_scheduler_witness_matches_native_churn(self):
        self.assertEqual(
            expected_tasks(0, 64, 29), {"operations": 64, "witness": 260116544}
        )
        self.assertNotEqual(expected_tasks(0, 64, 29), expected_tasks(1, 64, 29))

    def test_vector_witness_covers_all_elements_and_rounds(self):
        self.assertEqual(
            expected_vector(0, 64, 29), {"operations": 262144, "witness": 2357248}
        )
