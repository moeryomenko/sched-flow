import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest


BINARY = os.environ.get("SCHED_FLOW_STORAGE_REFERENCE")
SCRATCH = os.environ.get("SCHED_FLOW_STORAGE_SCRATCH")
MANAGED = os.environ.get("SCHED_FLOW_IO_WORKLOADS_BINARY")

sys.path.insert(0, str(Path(__file__).parent / "io-workloads"))
from storage_pair import order_hash, validate_capture, validate_design


class StoragePairTest(unittest.TestCase):
    def test_schedule_and_capture_pin(self):
        design = {
            "schema_version": 1,
            "binary_sha256": "a" * 64,
            "io": "direct",
            "direction": "mixed",
            "block_bytes": 4096,
            "queue_depth": 4,
            "operations": 17,
            "seed": 29,
            "repetitions": 6,
            "fixed": "ordinary",
            "candidate": "registered",
        }
        schedules = validate_design(design)
        self.assertEqual(len(set(schedules)), 7)
        self.assertEqual(order_hash(17, 29), schedules[0])
        with self.assertRaises(ValueError):
            validate_design(design | {"candidate": "iopoll", "io": "buffered"})
        row = {
            "schema_version": 1,
            "backend": "raw-liburing",
            "device": "259:3",
            "completed_reads": 9,
            "completed_writes": 8,
            "completed_bytes": 17 * 4096,
            "block_bytes": 4096,
            "queue_depth": 4,
            "seed": 29,
            "order_hash_u64": schedules[0],
            "direct": True,
            "random": True,
            "fixed_buffers": True,
            "fixed_files": True,
            "ring_mode": "ordinary",
            "completion_batch_limit": 1,
            "wall_ns": 2000,
            "submit_reap_thread_cpu_ns": 50,
        }
        self.assertGreater(
            validate_capture(row, design, 29, schedules[0], "registered", "259:3"),
            0,
        )
        for field, value in (
            ("order_hash_u64", schedules[1]),
            ("device", "1:2"),
            ("fixed_files", False),
            ("phase_counters", {}),
            ("cancellation", {}),
        ):
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate_capture(
                    row | {field: value},
                    design,
                    29,
                    schedules[0],
                    "registered",
                    "259:3",
                )


@unittest.skipUnless(
    BINARY and SCRATCH, "set the storage binary and block-backed scratch directory"
)
class StorageReferenceTest(unittest.TestCase):
    def execute(self, directory, mode, order, operation, count=17, *, options=()):
        return subprocess.run(
            [
                BINARY,
                str(directory),
                mode,
                order,
                operation,
                "4096",
                "4",
                str(count),
                *options,
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )

    def test_partial_final_batch_and_anonymous_file_cleanup(self):
        for mode, order, operation, counts in (
            ("buffered", "sequential", "read", (17, 0)),
            ("direct", "random", "mixed", (9, 8)),
            ("direct", "sequential", "write", (0, 17)),
        ):
            with self.subTest(mode=mode, operation=operation):
                with tempfile.TemporaryDirectory(dir=SCRATCH) as scratch:
                    result = self.execute(scratch, mode, order, operation)
                    if result.returncode == 77:
                        self.skipTest(result.stderr.strip())
                    self.assertEqual(result.returncode, 0, result.stderr)
                    receipt = json.loads(result.stdout)
                    self.assertEqual(receipt["completed_reads"], counts[0])
                    self.assertEqual(receipt["completed_writes"], counts[1])
                    self.assertEqual(receipt["completed_bytes"], 17 * 4096)
                    self.assertEqual(receipt["submit_calls"], 5)
                    self.assertEqual(list(Path(scratch).iterdir()), [])

    def test_existing_file_and_zero_operations_are_refused(self):
        with tempfile.TemporaryDirectory(dir=SCRATCH) as scratch:
            file = Path(scratch) / "existing"
            file.write_bytes(b"fixture")
            self.assertNotEqual(
                self.execute(file, "direct", "random", "write").returncode, 0
            )
            self.assertNotEqual(
                self.execute(scratch, "direct", "random", "write", count=0).returncode,
                0,
            )
            self.assertEqual(file.read_bytes(), b"fixture")

    def test_registered_io_and_batched_completions(self):
        with tempfile.TemporaryDirectory(dir=SCRATCH) as scratch:
            result = self.execute(
                scratch,
                "direct",
                "random",
                "mixed",
                options=(
                    "--fixed-files",
                    "--fixed-buffers",
                    "--cq-batch",
                    "4",
                    "--phase-counters",
                ),
            )
            if result.returncode == 77:
                self.skipTest(result.stderr.strip())
            self.assertEqual(result.returncode, 0, result.stderr)
            row = json.loads(result.stdout)
            self.assertTrue(row["fixed_files"] and row["fixed_buffers"])
            self.assertEqual(row["completed_reads"] + row["completed_writes"], 17)
            self.assertEqual(row["sampled_sq_ready_peak"], 4)
            self.assertLessEqual(row["completion_batches"], 17)
            self.assertGreaterEqual(row["completion_batches"], row["submit_calls"])
            self.assertEqual(
                row["phase_counters"]["scope"], "storage-submit-reap-thread"
            )
            self.assertEqual(len(row["phase_counters"]["counters"]), 12)

    def test_polling_requires_explicit_compatible_modes(self):
        with tempfile.TemporaryDirectory(dir=SCRATCH) as scratch:
            result = self.execute(
                scratch, "buffered", "sequential", "read", options=("--iopoll",)
            )
            self.assertEqual(result.returncode, 1)
            self.assertIn("requires direct", result.stderr)
            result = self.execute(
                scratch,
                "direct",
                "sequential",
                "read",
                options=("--sqpoll", "--iopoll"),
            )
            self.assertEqual(result.returncode, 1)
            self.assertIn("duplicate", result.stderr)

    def test_cancellation_reaps_both_completions_outside_timed_work(self):
        with tempfile.TemporaryDirectory(dir=SCRATCH) as scratch:
            result = self.execute(
                scratch, "direct", "random", "mixed", options=("--cancel-probe",)
            )
            if result.returncode == 77:
                self.skipTest(result.stderr.strip())
            self.assertEqual(result.returncode, 0, result.stderr)
            row = json.loads(result.stdout)
            self.assertEqual(row["completed_reads"] + row["completed_writes"], 17)
            cancellation = row["cancellation"]
            self.assertIn(
                cancellation["status"],
                ("canceled", "completion-won-race", "unsupported"),
            )
            self.assertGreaterEqual(
                cancellation["cancel_submit_to_request_observed_ns"], 0
            )
            self.assertGreaterEqual(
                cancellation["cancel_submit_to_target_observed_ns"], 0
            )
            self.assertEqual(
                cancellation["request_result"] == 0,
                cancellation["status"] == "canceled",
            )
            self.assertEqual(list(Path(scratch).iterdir()), [])


@unittest.skipUnless(
    MANAGED and SCRATCH, "set managed FILE binary and scratch directory"
)
class StorageManagedTest(unittest.TestCase):
    def test_explicit_hardware_arm_shares_checks_but_not_legacy_backend(self):
        driver = runpy.run_path(
            str(Path(__file__).parent / "io-workloads" / "replay.py")
        )
        ledger = driver["generate"]("file", count=4, spacing_ns=8_000_000)
        cpu = min(os.sched_getaffinity(0))
        with tempfile.TemporaryDirectory(dir=SCRATCH) as scratch:
            result = driver["replay"](
                json.dumps(ledger).encode(),
                Path(MANAGED),
                "fixed",
                cpu,
                hardware_scratch=Path(scratch),
            )
            if result.get("status") == "UNSUPPORTED":
                self.skipTest(result["reason"])
            self.assertEqual(list(Path(scratch).iterdir()), [])
        self.assertEqual(result["arm"], "hardware-buffered")
        self.assertEqual(result["backend"], "managed-hardware-buffered-file-avx2")
        self.assertGreater(result["verified_writes"], 0)
        self.assertEqual(result["trace_losses"], 0)
        self.assertRegex(result["storage_device"], r"^\d+:\d+$")
        with self.assertRaisesRegex(ValueError, "unexpected FILE backend"):
            driver["file_delays"](result)
