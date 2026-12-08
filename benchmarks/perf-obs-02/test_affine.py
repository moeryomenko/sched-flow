import json
import os
import subprocess
import unittest


class MatchedAffineTest(unittest.TestCase):
    def run_arm(self, arm, elements, segment):
        binary = os.environ["PERF_OBS_02_BINARY"]
        return subprocess.run(
            [binary, arm, "3", str(elements), str(segment)],
            text=True,
            capture_output=True,
            check=False,
        )

    def test_direct_and_inline_match_on_tails(self):
        for elements in (7, 9, 31, 33, 4097):
            for segment in (8, 32, 4096):
                receipts = []
                for arm in ("direct-full", "direct-segmented", "ts-inline"):
                    with self.subTest(elements=elements, segment=segment, arm=arm):
                        result = self.run_arm(arm, elements, segment)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        receipt = json.loads(result.stdout)
                        self.assertEqual(receipt["status"], "ok")
                        self.assertEqual(receipt["completed_operations"], 3)
                        self.assertEqual(receipt["elements"], elements)
                        self.assertEqual(receipt["buffer_alignment_bytes"], 64)
                        self.assertEqual(
                            receipt["placement"]["status"], "matched_at_snapshots"
                        )
                        self.assertEqual(
                            receipt["checksum"],
                            sum(i % 1024 + 3 for i in range(elements)),
                        )
                        receipts.append(receipt)
                self.assertEqual(len({r["checksum"] for r in receipts}), 1)

    def test_fixed_workload_segment_geometry_matrix(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        elements = 1_310_720
        segment_sizes = (8, 32, 128, 512, 2048, 4096, 16384, 65536, 262144, 1310720)
        for segment in segment_sizes:
            for arm in ("direct-segmented", "ts-inline", "ts-managed"):
                with self.subTest(segment=segment, arm=arm):
                    result = self.run_arm(arm, elements, segment)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    receipt = json.loads(result.stdout)
                    expected_segments = (elements + segment - 1) // segment
                    self.assertEqual(receipt["elements"], elements)
                    self.assertEqual(
                        receipt["segments_per_operation"], expected_segments
                    )
                    self.assertEqual(receipt["planned_segments"], expected_segments * 3)
                    self.assertEqual(receipt["planned_logical_bytes"], elements * 8 * 3)
                    self.assertEqual(receipt["actual_segments"], expected_segments * 3)
                    self.assertEqual(receipt["actual_logical_bytes"], elements * 8 * 3)
                    self.assertEqual(receipt["status"], "ok")
            with self.subTest(segment=segment, arm="ves-registered"):
                result = self.run_arm("ves-registered", elements, segment)
                hooks_compiled = os.environ["PERF_OBS_02_RUNTIME_COUNTERS"] == "1"
                if segment > 4096 or (not hooks_compiled and segment != 4096):
                    self.assertEqual(result.returncode, 77, result.stderr)
                    self.assertIn("segment", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    receipt = json.loads(result.stdout)
                    expected_segments = (elements + segment - 1) // segment
                    self.assertEqual(
                        receipt["segments_per_operation"], expected_segments
                    )
                    self.assertEqual(receipt["actual_segments"], expected_segments * 3)
                    self.assertEqual(receipt["actual_logical_bytes"], elements * 8 * 3)

    def test_separate_combined_buffer_footprint_sweep(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        footprints = (16 * 1024, 1024 * 1024, 48 * 1024 * 1024, 128 * 1024 * 1024)
        for footprint in footprints:
            elements = footprint // 8
            for cache in ("warm", "cold"):
                for arm in ("ts-managed", "ves-registered"):
                    with self.subTest(footprint_bytes=footprint, cache=cache, arm=arm):
                        result = subprocess.run(
                            [binary, arm, "1", str(elements), "4096", "--cache", cache],
                            text=True,
                            capture_output=True,
                            check=False,
                        )
                        self.assertEqual(result.returncode, 0, result.stderr)
                        receipt = json.loads(result.stdout)
                        self.assertEqual(receipt["combined_buffer_bytes"], footprint)
                        self.assertEqual(receipt["planned_logical_bytes"], footprint)
                        self.assertEqual(receipt["actual_logical_bytes"], footprint)
                        self.assertEqual(
                            receipt["actual_segments"], (elements + 4095) // 4096
                        )
                        self.assertEqual(receipt["cache_protocol"], cache)
                        self.assertEqual(receipt["status"], "ok")

    def test_zero_length_is_rejected(self):
        for arm in (
            "direct-full",
            "direct-segmented",
            "ts-inline",
            "ts-managed",
            "ves-registered",
        ):
            with self.subTest(arm=arm):
                result = self.run_arm(arm, 0, 8)
                self.assertEqual(result.returncode, 1)
                self.assertEqual(result.stderr, "workload exceeds execution bounds\n")

    def test_registered_geometry_is_not_faked(self):
        result = self.run_arm("ves-registered", 65537, 65536)
        self.assertEqual(result.returncode, 77)
        self.assertIn("segment", result.stderr)

    def test_managed_arms_match_full_buffers(self):
        for elements in (7, 9, 31, 33, 4097):
            for arm in ("ts-managed", "ves-registered"):
                with self.subTest(elements=elements, arm=arm):
                    result = self.run_arm(arm, elements, 4096)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    receipt = json.loads(result.stdout)
                    self.assertEqual(receipt["status"], "ok")
                    self.assertEqual(
                        receipt["checksum"], sum(i % 1024 + 3 for i in range(elements))
                    )
                    self.assertEqual(
                        receipt["segments_per_operation"], (elements + 4095) // 4096
                    )

    def test_bounded_inflight_has_equal_work(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for lanes in (1, 2, 4, 8, 16):
            receipts = []
            for arm in ("ts-managed", "ves-registered"):
                with self.subTest(lanes=lanes, arm=arm):
                    result = subprocess.run(
                        [binary, arm, "32", "33", "4096", str(lanes)],
                        text=True,
                        capture_output=True,
                        check=False,
                    )
                    self.assertEqual(
                        result.returncode, 0 if lanes == 1 else 1, result.stderr
                    )
                    receipt = json.loads(result.stdout)
                    if lanes > 1:
                        self.assertEqual(
                            receipt["invalid_reason"], "requested_overlap_not_proven"
                        )
                    self.assertEqual(receipt["completed_operations"], 32)
                    self.assertEqual(receipt["requested_inflight"], lanes)
                    self.assertEqual(receipt["buffer_alignment_bytes"], 64)
                    self.assertEqual(
                        receipt["placement"]["status"], "matched_at_snapshots"
                    )
                    self.assertEqual(receipt["successful_completions"], 32)
                    self.assertGreaterEqual(
                        receipt["process_cpu_ns"], receipt["execution_process_cpu_ns"]
                    )
                    self.assertGreaterEqual(receipt["placement_observer_wall_ns"], 0)
                    self.assertGreaterEqual(
                        receipt["placement_observer_caller_cpu_ns"], 0
                    )
                    self.assertGreaterEqual(
                        receipt["drain_inclusive_wall_ns"], receipt["wall_ns"]
                    )
                    self.assertEqual(
                        receipt["attempts"],
                        32 + receipt["busy_retries"] + receipt["queue_full_retries"],
                    )
                    receipts.append(receipt)
            if len(receipts) == 2:
                self.assertEqual(receipts[0]["checksum"], receipts[1]["checksum"])

    def test_fixed_pool_keeps_footprint_and_rotates_all_buffers(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for lanes in (1, 2, 4, 8, 16):
            for arm in ("ts-managed", "ves-registered"):
                with self.subTest(lanes=lanes, arm=arm):
                    result = subprocess.run(
                        [binary, arm, "32", "33", "4096", str(lanes), "--pool", "16"],
                        text=True,
                        capture_output=True,
                        check=False,
                    )
                    self.assertEqual(
                        result.returncode, 0 if lanes == 1 else 1, result.stderr
                    )
                    receipt = json.loads(result.stdout)
                    if lanes > 1:
                        self.assertEqual(
                            receipt["invalid_reason"], "requested_overlap_not_proven"
                        )
                    self.assertEqual(receipt["completed_operations"], 32)
                    self.assertEqual(receipt["requested_inflight"], lanes)
                    self.assertEqual(receipt["buffer_pool_size"], 16)
                    self.assertEqual(receipt["combined_buffer_bytes"], 33 * 8 * 16)
                    self.assertEqual(receipt["buffer_operations"], [2] * 16)
                    self.assertEqual(receipt["useful_work_check"], "PASS")

    def test_fixed_pool_rotates_across_partial_and_nondivisible_batches(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for lanes in (1, 3, 4, 5):
            for arm in ("ts-managed", "ves-registered"):
                with self.subTest(lanes=lanes, arm=arm):
                    result = subprocess.run(
                        [binary, arm, "13", "33", "4096", str(lanes), "--pool", "5"],
                        text=True,
                        capture_output=True,
                        check=False,
                    )
                    self.assertEqual(
                        result.returncode, 0 if lanes == 1 else 1, result.stderr
                    )
                    receipt = json.loads(result.stdout)
                    if lanes > 1:
                        self.assertEqual(
                            receipt["invalid_reason"], "requested_overlap_not_proven"
                        )
                    self.assertEqual(receipt["completed_operations"], 13)
                    self.assertEqual(receipt["successful_completions"], 13)
                    self.assertEqual(receipt["buffer_pool_size"], 5)
                    self.assertEqual(receipt["buffer_operations"], [3, 3, 3, 2, 2])
                    self.assertEqual(receipt["useful_work_check"], "PASS")

    def test_pool_option_requires_explicit_batch_depth(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        result = subprocess.run(
            [binary, "ts-managed", "13", "33", "4096", "--pool", "5"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr, "--pool requires an INFLIGHT argument\n")
        duplicate = subprocess.run(
            [
                binary,
                "ts-managed",
                "13",
                "33",
                "4096",
                "3",
                "--pool",
                "5",
                "--pool",
                "5",
            ],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(duplicate.returncode, 1)
        self.assertEqual(duplicate.stderr, "unexpected command argument\n")

    def test_partial_batch_and_unused_lanes(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for count in (3, 35):
            receipts = []
            for arm in ("ts-managed", "ves-registered"):
                result = subprocess.run(
                    [binary, arm, str(count), "4097", "4096", "16"],
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 1, result.stderr)
                receipt = json.loads(result.stdout)
                self.assertEqual(
                    receipt["invalid_reason"], "requested_overlap_not_proven"
                )
                self.assertEqual(receipt["completed_operations"], count)
                self.assertEqual(receipt["successful_completions"], count)
                self.assertEqual(receipt["combined_buffer_bytes"], 4097 * 8 * 16)
                self.assertLessEqual(receipt["max_unreaped"], 16)
                receipts.append(receipt)
            self.assertEqual(receipts[0]["checksum"], receipts[1]["checksum"])

    def test_cache_protocols_preserve_useful_work(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        receipts = []
        for protocol in ("warm", "cold"):
            result = subprocess.run(
                [binary, "direct-segmented", "3", "33", "8", "--cache", protocol],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            receipt = json.loads(result.stdout)
            self.assertEqual(receipt["cache_protocol"], protocol)
            receipts.append(receipt)
        self.assertEqual(receipts[0]["checksum"], receipts[1]["checksum"])
        self.assertEqual(receipts[1]["cache_prime_sum"], 0)
        self.assertGreater(receipts[0]["cache_prime_sum"], 0)

    def test_batch_cache_protocols_keep_arms_matched(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for protocol in ("warm", "cold"):
            receipts = []
            for arm in ("ts-managed", "ves-registered"):
                result = subprocess.run(
                    [binary, arm, "7", "33", "4096", "4", "--cache", protocol],
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 1, result.stderr)
                receipt = json.loads(result.stdout)
                self.assertEqual(
                    receipt["invalid_reason"], "requested_overlap_not_proven"
                )
                self.assertEqual(receipt["cache_protocol"], protocol)
                receipts.append(receipt)
            self.assertEqual(receipts[0]["checksum"], receipts[1]["checksum"])
            self.assertEqual(
                receipts[0]["cache_prime_sum"], receipts[1]["cache_prime_sum"]
            )

    def test_opt_in_phase_samples_are_ordered(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        for arm in ("ts-managed", "ves-registered"):
            result = subprocess.run(
                [binary, arm, "7", "33", "4096", "4", "--diagnostic"],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertIn(result.returncode, (0, 1), result.stderr)
            receipt = json.loads(result.stdout)
            self.assertEqual(receipt["mode"], "diagnostic")
            if result.returncode == 1:
                self.assertEqual(
                    receipt["invalid_reason"], "requested_overlap_not_proven"
                )
            self.assertLessEqual(receipt["observed_overlap_lower_bound"], 4)
            self.assertEqual(len(receipt["phase_samples"]), 7)
            for sample in receipt["phase_samples"]:
                self.assertLessEqual(sample["first_attempt_ns"], sample["submit_ns"])
                self.assertLessEqual(sample["submit_ns"], sample["completion_ns"])
                self.assertLessEqual(sample["submit_ns"], sample["start_return_ns"])
                self.assertLessEqual(sample["completion_ns"], sample["wait_return_ns"])
                self.assertGreater(sample["completion_tid"], 0)
                self.assertEqual(
                    sample["completion_cpu"], receipt["placement"]["expected_cpu"]
                )
            if receipt["runtime_counters"] is None:
                self.assertEqual(
                    receipt["unsupported_phases"],
                    ["queue_residence", "lease", "kernel"],
                )
                self.assertIn("segments", receipt["unsupported_counters"])
            else:
                self.assertEqual(
                    receipt["unsupported_phases"],
                    [
                        "complete_queue_residence",
                        "complete_lease_duration",
                        "kernel_total",
                    ],
                )
                self.assertNotIn("segments", receipt["unsupported_counters"])
            self.assertFalse(receipt["retry_trace_overflow"])
            self.assertEqual(
                len(receipt["retry_phase_samples"]),
                receipt["busy_retries"] + receipt["queue_full_retries"],
            )

    def test_primary_run_has_no_phase_samples(self):
        binary = os.environ["PERF_OBS_02_BINARY"]
        result = subprocess.run(
            [binary, "ts-managed", "3", "33", "4096", "2"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(result.returncode, 1, result.stderr)
        receipt = json.loads(result.stdout)
        self.assertEqual(receipt["invalid_reason"], "requested_overlap_not_proven")
        self.assertEqual(receipt["mode"], "primary")
        self.assertEqual(receipt["instrumentation"], "completion-accounting")
        self.assertNotIn("phase_samples", receipt)


if __name__ == "__main__":
    unittest.main()
