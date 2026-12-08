import json
import os
import subprocess
import unittest

from remote_free_run import audit

BINARY = os.environ.get("SCHED_FLOW_REMOTE_FREE_BINARY")


@unittest.skipUnless(BINARY, "set SCHED_FLOW_REMOTE_FREE_BINARY to the native fixture")
class RemoteFreeTests(unittest.TestCase):
    def invoke(self, route, traffic, workers, *extra):
        cpu = min(os.sched_getaffinity(0))
        result = subprocess.run(
            [
                BINARY,
                route,
                traffic,
                "16",
                str(workers),
                ",".join([str(cpu)] * workers),
                *extra,
            ],
            capture_output=True,
            timeout=15,
            check=True,
        )
        return json.loads(result.stdout)

    def test_retired_owner_leaves_one_full_batch_for_successor(self):
        for traffic, batch in (("continuous", 8), ("bursty", 64)):
            with self.subTest(traffic=traffic):
                row = self.invoke("ring", traffic, 2, "retire-pending")
                owners = row["workers"]
                retirement = row["retirement"]
                self.assertEqual(retirement["successor_collected"], batch)
                self.assertEqual(retirement["deferred"], batch)
                self.assertEqual(owners[0]["collected"], 128 - batch)
                self.assertEqual(owners[1]["collected"], 128)
                self.assertGreater(retirement["enqueue_to_collect_upper_ns"], 0)

    def test_fan_in_and_fan_out_assign_frees_to_different_threads(self):
        fan_in = self.invoke("many-to-one", "continuous", 3)["workers"]
        fan_out = self.invoke("one-to-many", "continuous", 3)["workers"]
        self.assertEqual([row["frees"] for row in fan_in], [0, 64, 64])
        self.assertEqual([row["collected"] for row in fan_in], [128, 0, 0])
        self.assertEqual([row["frees"] for row in fan_out], [256, 0, 0])
        self.assertEqual([row["collected"] for row in fan_out], [0, 128, 128])

    def test_receipt_audit_rejects_mismatched_frees(self):
        cpu = min(os.sched_getaffinity(0))
        row = self.invoke("many-to-one", "bursty", 4)
        arm = ("many-to-one", "bursty", False)
        self.assertEqual(audit(row, [cpu] * 4, arm, 16)["operations"], 128)
        row["workers"][1]["remote_frees"] -= 1
        with self.assertRaisesRegex(ValueError, "worker 1"):
            audit(row, [cpu] * 4, arm, 16)
