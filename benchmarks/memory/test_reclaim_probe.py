import json
import os
import subprocess
import unittest

from reclaim_probe import check_reclaim, pressure_window


def sample(time, *, high=0, stalled=0, oom=0, path="/test", local=True):
    return {
        "monotonic_ns": time,
        "cgroup_scope": {"value": {"visible_limits": [{"path": path}]}},
        "cgroup": {
            "memory.events.local": (
                {"status": "available", "value": f"high {high}\noom {oom}\noom_kill 0"}
                if local
                else {"status": "unavailable"}
            ),
            "memory.pressure": {
                "status": "available",
                "value": f"some avg10=0.00 total={stalled}\nfull avg10=0.00 total=0",
            },
        },
    }


class PressureWindowTests(unittest.TestCase):
    def test_requires_both_observations(self):
        before = sample(10)
        self.assertEqual(
            pressure_window(before, sample(20, high=1))["status"], "INVALID"
        )
        self.assertEqual(
            pressure_window(before, sample(20, stalled=2))["status"], "INVALID"
        )
        self.assertEqual(
            pressure_window(before, sample(20, high=1, stalled=2)),
            {
                "status": "PASS",
                "high_events": 1,
                "stall_us": 2,
                "oom": 0,
                "oom_kill": 0,
            },
        )

    def test_oom_and_missing_counters_are_distinct(self):
        before = sample(10)
        self.assertEqual(
            pressure_window(before, sample(20, high=1, stalled=2, oom=1))["reason"],
            "oom-during-pressure-window",
        )
        self.assertEqual(
            pressure_window(before, sample(20, local=False))["status"], "UNSUPPORTED"
        )

    def test_scope_and_counter_regression_are_invalid(self):
        with self.assertRaisesRegex(ValueError, "scope changed"):
            pressure_window(sample(10), sample(20, path="/other"))
        with self.assertRaisesRegex(ValueError, "non-monotonic"):
            pressure_window(sample(10, high=1), sample(20))

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_RECLAIM_PRESSURE_BINARY"), "requires native fixture"
    )
    def test_repeated_reclaim_counts_and_faults_are_checked(self):
        for policy in ("fixed", "adaptive"):
            stdout = subprocess.check_output(
                [
                    os.environ["SCHED_FLOW_RECLAIM_PRESSURE_BINARY"],
                    policy,
                    "residency",
                    "3",
                ],
                timeout=10,
            )
            proof = check_reclaim(policy, stdout, cycles=3)
            self.assertEqual(proof["verified_cycles"], 3)
            self.assertGreater(proof["total_reclaimed_resident_bytes"], 0)
            row = json.loads(stdout)
            row["residency"]["verified_cycles"] = 2
            with self.assertRaisesRegex(ValueError, "repeated reclaim"):
                check_reclaim(policy, json.dumps(row).encode(), cycles=3)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_RECLAIM_PRESSURE_BINARY"), "requires native fixture"
    )
    def test_concurrent_reclaim_requires_all_worker_outcomes(self):
        for policy in ("fixed", "adaptive"):
            stdout = subprocess.check_output(
                [
                    os.environ["SCHED_FLOW_RECLAIM_PRESSURE_BINARY"],
                    policy,
                    "concurrent",
                    "3",
                ],
                timeout=10,
            )
            proof = check_reclaim(policy, stdout, cycles=3, concurrent=True)
            self.assertEqual(proof["verified_cycles"], 3)
            row = json.loads(stdout)
            row["concurrency"]["remote_frees"] = 2
            with self.assertRaisesRegex(ValueError, "remote_frees"):
                check_reclaim(
                    policy, json.dumps(row).encode(), cycles=3, concurrent=True
                )
