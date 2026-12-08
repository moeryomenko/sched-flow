import json
import os
from pathlib import Path
import subprocess
import unittest


BINARY = os.environ.get("SCHED_FLOW_SCHEDULER_CONTENTION_BINARY")


@unittest.skipUnless(
    BINARY, "set SCHED_FLOW_SCHEDULER_CONTENTION_BINARY for native checks"
)
class SchedulerContentionTest(unittest.TestCase):
    def invoke(self, *args):
        return subprocess.run(
            [str(Path(BINARY).resolve()), *map(str, args)],
            capture_output=True,
            text=True,
            timeout=15,
        )

    def test_submitters_complete_under_bounded_capacity(self):
        for submitters, workers, capacity in ((1, 1, 1), (6, 1, 1), (4, 2, 8)):
            with self.subTest(
                submitters=submitters, workers=workers, capacity=capacity
            ):
                result = self.invoke(submitters, workers, capacity, 500)
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                self.assertEqual(row["completed"], submitters * 500)
                self.assertEqual(row["capacity"], capacity)
                self.assertEqual(len(row["submitter_metrics"]), submitters)
                for submitter in row["submitter_metrics"]:
                    self.assertEqual(submitter["completed"], 500)
                    self.assertGreater(
                        submitter["accepted_attempt_to_body_total_ns"], 0
                    )
                    self.assertGreater(
                        submitter["body_to_submitter_wakeup_total_ns"], 0
                    )

    def test_rejects_zero_capacity(self):
        result = self.invoke(1, 1, 0, 100)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_submitters_report_pinned_cpu_order(self):
        cpus = sorted(os.sched_getaffinity(0))
        pair = [cpus[-1], cpus[0]]
        result = self.invoke(2, 1, 2, 250, "--cpus", ",".join(map(str, pair)))
        self.assertEqual(result.returncode, 0, result.stderr)
        placements = json.loads(result.stdout)["thread_placement"]
        self.assertEqual([row["initial_cpu"] for row in placements], pair)
        self.assertTrue(all(row["observed_migrations"] == 0 for row in placements))

    def test_idle_profile_accounts_for_each_requested_gap(self):
        result = self.invoke(1, 1, 1, 8, "--idle-us", 100)
        self.assertEqual(result.returncode, 0, result.stderr)
        row = json.loads(result.stdout)
        self.assertEqual(row["completed"], 8)
        self.assertEqual(row["idle_us"], 100)
        timing = row["submitter_metrics"][0]
        self.assertGreaterEqual(timing["idle_total_ns"], 700_000)
        self.assertEqual(
            timing["idle_total_ns"] - 700_000, timing["idle_overshoot_total_ns"]
        )
        for key in (
            "process_voluntary_context_switches",
            "process_involuntary_context_switches",
        ):
            if row[key] is not None:
                self.assertGreaterEqual(row[key], 0)
