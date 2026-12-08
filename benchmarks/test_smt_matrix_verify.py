import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from smt_matrix_verify import (
    configuration,
    expected_captures,
    file_digest,
    recheck_capture,
    verify,
)


class MatrixArchiveTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.design = {
            "schema_version": 1,
            "workload": "mixed+avx2-fma",
            "policy": "fixed2",
            "steps": 120000,
            "footprint_kib": 512,
            "seconds": 30,
            "seed_base": 90300,
            "repetitions": 10,
            "starvation_budget_ns": 10_000_000,
            "binary_sha256": "binary",
            "patch_sha256": "patch",
            "cache_sha256": "cache",
        }
        self.orders = configuration(self.design)

    def store(self, path, value):
        path.write_text(json.dumps(value))
        return file_digest(path)

    def test_incomplete_measurement_cannot_claim_archival_verification(self):
        design_pin = self.store(self.root / "design.json", self.design)
        hardware_pin = self.store(self.root / "hardware.json", {})
        frozen_pin = self.store(
            self.root / "frozen.json",
            {
                "orders": self.orders,
                "thresholds": {"throughput": "49/50", "p99": "21/20"},
                "min_tail_samples": 1000,
                "warmup_seconds": 10,
                "qualification_seed": 90300,
                "evaluation_seeds": list(range(90301, 90311)),
            },
        )
        evidence = {
            "schema_version": 1,
            "status": "PASS",
            "qualification": {"status": "PASS"},
            "execution_mode": "measurement",
            "design_sha256": design_pin,
            "hardware_sha256": hardware_pin,
            "frozen_sha256": frozen_pin,
            "completed_blocks": 0,
            "captures": [{}] * 5,
            "statistical_evaluation": {"status": "NOT_RUN"},
        }
        receipt = self.root / "evidence.json"
        pin = self.store(receipt, evidence)
        with self.assertRaisesRegex(ValueError, "capture count"):
            verify(self.root, pin, design_pin)
        pin = self.store(receipt, evidence | {"execution_mode": "qualification"})
        with patch("smt_matrix_verify.recheck_capture", return_value={}) as recheck:
            report = verify(self.root, pin, design_pin)
        self.assertEqual(recheck.call_count, 5)
        self.assertEqual(report["statistical_evaluation"], {"status": "NOT_RUN"})

    def test_hash_and_reaudit_catch_tampering(self):
        expected = next(expected_captures(self.design, self.orders, "qualification"))[0]
        name, arm, seed, *_ = expected
        directory = self.root / name
        directory.mkdir()
        trace = directory / "trace.jsonl"
        trace_pin = self.store(trace, {"diagnostic": "synthetic input"})
        receipt_pin = self.store(
            directory / "environment.json",
            {
                "exit_code": 0,
                "binary_sha256": "binary",
                "candidate_diff_sha256": "patch",
                "cmake_cache_sha256": "cache",
                "trace_sha256": trace_pin,
                "argv": [
                    "binary",
                    "1",
                    "fixed2",
                    "50",
                    "0",
                    "1",
                    "120000",
                    "mixed+avx2-fma",
                    "512",
                    str(seed),
                    "0",
                    "0",
                    "matrix-isolated-ts",
                ],
            },
        )
        report = {
            "queue_saturation_observed": True,
            "cores": [{"primary": 2, "peer": 9, "classes": {"ts": {"samples": 10}}}],
        }
        saved = directory / "audit.json"
        entry = {
            "path": name,
            "arm": arm,
            "seed": seed,
            "status": "PASS",
            "exit_code": 0,
            "environment_sha256": receipt_pin,
            "trace_sha256": trace_pin,
            "audit_sha256": self.store(saved, report),
        }
        with patch("smt_matrix_verify.audit", return_value=report):
            result = recheck_capture(self.root, self.design, expected, entry)
            self.assertEqual(result["ts"][2]["samples"], 10)
            entry["audit_sha256"] = self.store(saved, report | {"changed": True})
            with self.assertRaisesRegex(ValueError, "saved audit differs"):
                recheck_capture(self.root, self.design, expected, entry)
        self.store(trace, {"changed": True})
        with self.assertRaisesRegex(ValueError, "identity differs"):
            recheck_capture(self.root, self.design, expected, entry)
