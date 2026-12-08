import json
import os
import subprocess
import unittest


class RuntimeCountersTest(unittest.TestCase):
    def test_sampled_runtime_phases_include_real_kernel_and_queue(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for arm in ("ts-managed", "ves-registered"):
            result = subprocess.run(
                [binary, arm, "2", "4097", "4096", "1", "--diagnostic"],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertIn(result.returncode, (0, 1), result.stderr)
            receipt = json.loads(result.stdout)
            if result.returncode == 1:
                self.assertEqual(
                    receipt["invalid_reason"], "requested_overlap_not_proven"
                )
            for sample in receipt["phase_samples"]:
                phase = sample["runtime_phases"]
                self.assertLessEqual(phase["submit_ns"], phase["first_queue_ns"])
                self.assertLessEqual(
                    phase["first_queue_ns"], phase["first_eligible_ns"]
                )
                self.assertLessEqual(
                    phase["first_kernel_start_ns"], phase["first_kernel_end_ns"]
                )
                self.assertLessEqual(
                    phase["first_kernel_end_ns"], phase["completion_publish_ns"]
                )
                self.assertLessEqual(
                    phase["completion_publish_ns"], phase["wait_return_ns"]
                )
                if arm == "ves-registered":
                    self.assertIsNotNone(phase["first_lease_acquire_ns"])
                    self.assertIsNotNone(phase["last_lease_release_ns"])

    def test_private_small_segment_geometry_matches_task_route(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for segment in (8, 32, 128, 512, 2048, 4096):
            receipts = []
            for arm in ("ts-managed", "ves-registered"):
                result = subprocess.run(
                    [binary, arm, "3", "4097", str(segment), "2", "--diagnostic"],
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertIn(result.returncode, (0, 1), result.stderr)
                receipt = json.loads(result.stdout)
                if result.returncode == 1:
                    self.assertEqual(
                        receipt["invalid_reason"], "requested_overlap_not_proven"
                    )
                receipts.append(receipt)
            self.assertEqual(receipts[0]["checksum"], receipts[1]["checksum"])
            self.assertEqual(
                receipts[1]["runtime_counters"]["totals"]["segments"],
                3 * ((4097 + segment - 1) // segment),
            )

    def test_registered_counts_include_every_segment(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        result = subprocess.run(
            [binary, "ves-registered", "8", "4097", "4096", "4", "--diagnostic"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertIn(result.returncode, (0, 1), result.stderr)
        receipt = json.loads(result.stdout)
        if result.returncode == 1:
            self.assertEqual(receipt["invalid_reason"], "requested_overlap_not_proven")
        counters = receipt["runtime_counters"]
        self.assertFalse(counters["overflow"])
        totals = counters["totals"]
        self.assertEqual(totals["submission_attempts"], receipt["attempts"])
        self.assertGreaterEqual(totals["queue_attempts"], 8)
        self.assertEqual(totals["queue_accepted"], 8)
        self.assertEqual(totals["segments"], 16)
        self.assertEqual(totals["segment_admissions"], 16)
        self.assertEqual(totals["segment_settlements"], 16)
        self.assertEqual(totals["completions"], 8)
        self.assertGreater(totals["lease_acquisitions"], 0)
        self.assertGreater(totals["lease_releases"], 0)
        self.assertIn("wakeups", receipt["unsupported_counters"])
        self.assertNotIn("fabric_notify_one_calls", receipt["unsupported_counters"])
        self.assertEqual(
            totals["segments"],
            sum(thread["counts"]["segments"] for thread in counters["threads"]),
        )
        self.assertEqual(
            totals["fabric_notify_one_calls"],
            sum(
                thread["counts"]["fabric_notify_one_calls"]
                for thread in counters["threads"]
            ),
        )
        thread_cpu_samples = []
        for thread in counters["threads"]:
            self.assertIn("thread_cpu_samples", thread)
            self.assertIn("thread_cpu_valid", thread)
            self.assertIn("sampled_thread_cpu_ns", thread)
            cpu_ns = thread["sampled_thread_cpu_ns"]
            if thread["thread_cpu_valid"]:
                self.assertGreaterEqual(thread["thread_cpu_samples"], 2)
                self.assertIsInstance(cpu_ns, int)
                self.assertGreaterEqual(cpu_ns, 0)
                thread_cpu_samples.append(cpu_ns)
            else:
                self.assertIsNone(cpu_ns)
        self.assertTrue(thread_cpu_samples)


if __name__ == "__main__":
    unittest.main()
