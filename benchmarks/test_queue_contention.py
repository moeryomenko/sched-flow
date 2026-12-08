import json
import os
from pathlib import Path
import subprocess
import unittest


BINARY = os.environ.get("SCHED_FLOW_QUEUE_CONTENTION_BINARY")


@unittest.skipUnless(BINARY, "set SCHED_FLOW_QUEUE_CONTENTION_BINARY for native checks")
class QueueContentionTest(unittest.TestCase):
    def invoke(self, *args):
        return subprocess.run(
            [str(Path(BINARY).resolve()), *map(str, args)],
            capture_output=True,
            text=True,
            timeout=15,
        )

    def test_queue_topologies_transfer_all_values(self):
        for producers, consumers in ((1, 1), (3, 1), (1, 3), (3, 3)):
            with self.subTest(producers=producers, consumers=consumers):
                result = self.invoke(producers, consumers, 1, 250)
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                self.assertEqual(row["completed"], producers * 250)
                self.assertEqual(row["capacity"], 1)
                self.assertGreater(row["wall_ns"], 0)
                self.assertEqual(row["process_cpu_status"], "available")
                self.assertGreater(row["process_cpu_ns"], 0)
                for role, count in (("producer", producers), ("consumer", consumers)):
                    workers = [w for w in row["workers"] if w["role"] == role]
                    self.assertEqual(len(workers), count)
                    self.assertEqual(
                        sum(w["completed"] for w in workers), producers * 250
                    )
                    for worker in workers:
                        self.assertEqual(
                            worker["busy"] + worker["backpressure"], worker["yields"]
                        )

    def test_invalid_operation_bound(self):
        result = self.invoke(32, 1, 32, 1_000_000)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_explicit_queue_placement_uses_allowed_cpus_in_role_order(self):
        cpus = sorted(os.sched_getaffinity(0))
        pair = [cpus[0], cpus[-1]]
        result = self.invoke(1, 1, 4, 250, "--cpus", ",".join(map(str, pair)))
        self.assertEqual(result.returncode, 0, result.stderr)
        row = json.loads(result.stdout)
        self.assertEqual(
            [thread["final_cpu"] for thread in row["thread_placement"]], pair
        )
        self.assertTrue(
            all(thread["affinity_verified"] for thread in row["thread_placement"])
        )

        rejected = self.invoke(1, 1, 4, 250, "--cpus", cpus[0])
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("one logical CPU per fixture thread", rejected.stderr)

    def test_counter_layouts_reconcile_identical_update_counts(self):
        for layout in ("counter-shared", "counter-packed", "counter-padded"):
            with self.subTest(layout=layout):
                result = self.invoke(layout, 4, 12000)
                if result.returncode == 77:
                    self.assertIn("unavailable", result.stderr)
                    self.assertEqual(result.stdout, "")
                    continue
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                self.assertEqual(row["completed"], 48000)
                self.assertEqual(row["layout"], layout)
                stride = row["counter_stride_bytes"]
                if layout == "counter-shared":
                    self.assertEqual(stride, 0)
                elif layout == "counter-packed":
                    self.assertLessEqual(stride, row["cache_line_bytes"])
                else:
                    self.assertEqual(stride, row["cache_line_bytes"])

    def test_static_operations_complete_and_retire_with_shared_or_distinct_slots(self):
        cpu = min(os.sched_getaffinity(0))
        for slots in (1, 3):
            with self.subTest(slots=slots):
                result = self.invoke(
                    "operation-state", 3, slots, 2000, "--cpus", f"{cpu},{cpu},{cpu}"
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                row = json.loads(result.stdout)
                self.assertEqual(row["completed"], 6000)
                self.assertEqual(row["slots"], slots)
                self.assertGreater(row["backing_bytes_per_slot"], 0)
                self.assertEqual(len(row["busy_by_worker"]), 3)
                if slots == 3:
                    self.assertEqual(row["busy_by_worker"], [0, 0, 0])
