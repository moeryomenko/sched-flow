import json
import os
import subprocess
import unittest

from capacity_plan import demand_fairness
from capacity_run import audit_capture

BINARY = os.environ.get("SCHED_FLOW_CAPACITY_BINARY")


@unittest.skipUnless(BINARY, "set SCHED_FLOW_CAPACITY_BINARY for the installed fixture")
class CapacityNativeTest(unittest.TestCase):
    def invoke(self, *args):
        return subprocess.run(
            [BINARY, *map(str, args)], capture_output=True, text=True, timeout=15
        )

    def test_fixed_and_adaptive_match_remote_work_and_retire(self):
        cpu = min(os.sched_getaffinity(0))
        for policy in ("fixed", "adaptive"):
            with self.subTest(policy=policy):
                result = self.invoke(
                    policy, 2, 256, 100, 100, 50, "mixed", f"{cpu},{cpu}"
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                self.assertEqual(sum(slot["freed"] for slot in row["owners"]), 500)
                self.assertEqual(
                    sum(slot["remote_frees"] for slot in row["owners"]), 500
                )
                self.assertEqual(demand_fairness(row["owners"])["jain"], 1)
                case = {
                    "worker_cpus": [cpu, cpu],
                    "object_bytes": 256,
                    "lifetime": "mixed",
                    "remote_free_percent": 100,
                    "ves_percent": 50,
                }
                summary = audit_capture(row, case, policy, seed=0, batches=100)
                self.assertEqual(summary["remote_frees"], 500)
                self.assertEqual(summary["cross_round_frees"], 50)
                self.assertEqual(summary["max_held_rounds"], 2)
                with self.assertRaisesRegex(ValueError, "remote-free accounting"):
                    bad = row | {
                        "owners": [
                            row["owners"][0] | {"remote_frees": 0},
                            row["owners"][1],
                        ]
                    }
                    audit_capture(bad, case, policy, seed=0, batches=100)
                if policy == "adaptive":
                    self.assertLessEqual(
                        row["sampled_peak_committed_bytes"], row["budget_bytes"]
                    )
                    self.assertEqual(row["final_remote_pending"], 0)
                    self.assertEqual(row["final_debt_bytes"], 0)

    def test_single_owner_rejects_remote_only_profile(self):
        result = self.invoke(
            "fixed", 1, 256, 100, 100, 50, "short", min(os.sched_getaffinity(0))
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(result.stdout)

    def test_heavy_tail_survives_multiple_rounds(self):
        cpu = min(os.sched_getaffinity(0))
        result = self.invoke("fixed", 1, 64, 24, 0, 50, "heavy-tailed", cpu)
        self.assertEqual(result.returncode, 0, result.stderr)
        row = json.loads(result.stdout)
        summary = audit_capture(
            row,
            {
                "worker_cpus": [cpu],
                "object_bytes": 64,
                "lifetime": "heavy-tailed",
                "remote_free_percent": 0,
                "ves_percent": 50,
            },
            "fixed",
            seed=0,
            batches=24,
        )
        self.assertEqual(summary["cross_round_frees"], 3)
        self.assertEqual(summary["max_held_rounds"], 7)

    def test_core_groups_are_bound_to_receipt(self):
        cpu = min(os.sched_getaffinity(0))
        result = self.invoke(
            "adaptive", 2, 256, 12, 50, 50, "short", f"{cpu},{cpu}", 0, "none", "0,0"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        row = json.loads(result.stdout)
        case = {
            "worker_cpus": [cpu, cpu],
            "worker_core_groups": [0, 0],
            "object_bytes": 256,
            "lifetime": "short",
            "remote_free_percent": 50,
            "ves_percent": 50,
        }
        audit_capture(row, case, "adaptive", seed=0, batches=12)
        with self.assertRaisesRegex(ValueError, "planned core groups"):
            audit_capture(
                row,
                case | {"worker_core_groups": [0, 1]},
                "adaptive",
                seed=0,
                batches=12,
            )

    def test_retired_owner_payload_is_freed_by_survivor(self):
        cpu = min(os.sched_getaffinity(0))
        case = {
            "worker_cpus": [cpu, cpu],
            "object_bytes": 256,
            "lifetime": "short",
            "remote_free_percent": 50,
            "ves_percent": 50,
            "phase_transition": "worker-retirement",
        }
        for policy in ("fixed", "adaptive"):
            with self.subTest(policy=policy):
                result = self.invoke(
                    policy,
                    2,
                    256,
                    12,
                    50,
                    50,
                    "short",
                    f"{cpu},{cpu}",
                    0,
                    "worker-retirement",
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                summary = audit_capture(row, case, policy, seed=0, batches=12)
                self.assertEqual(summary["offered"], 18)
                self.assertEqual(summary["allocated"], 18)
                self.assertEqual(summary["post_retirement_remote_frees"], 1)
                self.assertEqual(row["owners"][1]["retired_round"], 6)

    def test_large_objects_use_shared_scheduler_system_path(self):
        cpu = min(os.sched_getaffinity(0))
        for policy in ("fixed", "adaptive"):
            with self.subTest(policy=policy):
                result = self.invoke(
                    policy, 2, 1048576, 12, 100, 50, "short", f"{cpu},{cpu}"
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                case = {
                    "worker_cpus": [cpu, cpu],
                    "object_bytes": 1048576,
                    "lifetime": "short",
                    "remote_free_percent": 100,
                    "ves_percent": 50,
                }
                summary = audit_capture(row, case, policy, seed=0, batches=12)
                self.assertEqual(summary["system_allocations"], 24)
                self.assertEqual(summary["remote_frees"], 24)
                row["owners"][0]["system_allocations"] = 0
                with self.assertRaisesRegex(ValueError, "system fallback"):
                    audit_capture(row, case, policy, seed=0, batches=12)

    def test_detailed_mode_checks_live_fragmentation_accounting(self):
        cpu = min(os.sched_getaffinity(0))
        result = self.invoke(
            "adaptive", 1, 300, 12, 0, 0, "short", cpu, 0, "none", 0, "diagnostic"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        row = json.loads(result.stdout)
        case = {
            "worker_cpus": [cpu],
            "worker_core_groups": [0],
            "object_bytes": 300,
            "lifetime": "short",
            "remote_free_percent": 0,
            "ves_percent": 0,
        }
        summary = audit_capture(row, case, "adaptive", seed=0, batches=12)
        self.assertTrue(row["detailed_statistics"])
        sample = summary["diagnostics"]["allocator_tracking"][
            "sampled_peak_internal_fragmentation"
        ]
        self.assertEqual(sample["requested_bytes"], 300)
        self.assertGreater(sample["value"], 0)
        row["sampled_peak_internal_fragmentation_bytes"] = 0
        with self.assertRaisesRegex(ValueError, "fragmentation"):
            audit_capture(row, case, "adaptive", seed=0, batches=12)
