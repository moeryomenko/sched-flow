import os
import unittest

from reference_run import expected_tasks, expected_vector, expected_work, verify


class AllocatorReferenceTests(unittest.TestCase):
    def test_receipt_requires_same_work_and_worker_placement(self):
        cpu = min(os.sched_getaffinity(0))
        arm = {"allocator": "sched-flow", "version": "installed-package"}
        row = {
            "schema_version": 1,
            "allocator": "sched-flow",
            "allocator_version": "installed-package",
            "rounds": 2,
            "seed": 29,
            "wall_ns": 10,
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
