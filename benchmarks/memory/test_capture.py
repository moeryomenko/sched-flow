import json
import hashlib
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


HERE = Path(__file__).resolve().parent
BINARY = os.environ.get("SCHED_FLOW_MEMORY_BINARY")
REVISION = "a" * 40


@unittest.skipUnless(BINARY, "set SCHED_FLOW_MEMORY_BINARY to the built fixture")
class CaptureTest(unittest.TestCase):
    def capture(self, *extra):
        return subprocess.run(
            [
                sys.executable,
                str(HERE / "capture.py"),
                BINARY,
                "--revision",
                REVISION,
                "--build-description",
                "test",
                "--expected-sha256",
                hashlib.sha256(Path(BINARY).read_bytes()).hexdigest(),
                *extra,
            ],
            text=True,
            capture_output=True,
        )

    def test_capture_records_identity_and_dimensions(self):
        run = self.capture("--size", "16", "--batch", "3", "--rounds", "2")
        self.assertEqual(run.returncode, 0, run.stderr)
        report = json.loads(run.stdout)
        self.assertEqual(report["baseline"], "raw-system-malloc")
        self.assertEqual(report["revision"], REVISION)
        self.assertEqual(len(report["binary_sha256"]), 64)
        self.assertEqual(report["workload"]["remote_free_percent"], 0)
        self.assertEqual(report["workload"]["size_bytes"], 16)
        self.assertEqual(report["result"]["operations"], 6)
        self.assertGreater(report["result"]["elapsed_ns"], 0)

    def test_rejects_invalid_dimensions(self):
        for args in (
            ("--size", "15"),
            ("--batch", "0"),
            ("--size", "131072", "--batch", "4096"),
        ):
            with self.subTest(args=args):
                self.assertNotEqual(self.capture(*args).returncode, 0)

    def test_external_adapter_identity_and_workload(self):
        dimensions = {
            "size_bytes": 64,
            "producer_consumer": "1:1",
            "remote_free_percent": 0,
            "workers": 1,
            "lifetime": "fixed",
            "distribution": "uniform",
            "smt": "one-sibling",
            "ts_ves": "not-applicable",
            "vector_isa": "not-applicable",
            "working_set": "L1",
            "pressure": "normal",
            "load": "continuous",
            "worker_lifecycle": "stable",
            "workload_kind": "raw",
        }
        with tempfile.TemporaryDirectory() as directory:
            config = Path(directory) / "config.json"
            config.write_text(json.dumps(dimensions))
            adapter = Path(directory) / "adapter"
            adapter.write_text(
                "#!/usr/bin/env python3\nimport json,sys\n"
                "w=json.load(sys.stdin)\n"
                "print(json.dumps({'adapter_id':'fake','workload':w,'result':{}}))\n"
            )
            adapter.chmod(0o755)
            cmd = [
                sys.executable,
                str(HERE / "capture.py"),
                str(adapter),
                "--revision",
                REVISION,
                "--build-description",
                "test",
                "--adapter-config",
                str(config),
                "--adapter-id",
                "fake",
                "--expected-sha256",
                hashlib.sha256(adapter.read_bytes()).hexdigest(),
            ]
            run = subprocess.run(cmd, text=True, capture_output=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(json.loads(run.stdout)["workload"], dimensions)
            cmd[cmd.index("fake")] = "wrong"
            self.assertNotEqual(subprocess.run(cmd, capture_output=True).returncode, 0)
            cmd[cmd.index("wrong")] = "fake"
            for key, invalid in (
                ("workers", True),
                ("workers", 3),
                ("size_bytes", 15),
                ("remote_free_percent", 25),
                ("producer_consumer", "N:N"),
                ("smt", "both-siblings"),
                ("ts_ves", "50:50"),
                ("vector_isa", "AVX2"),
                ("pressure", "unknown"),
            ):
                broken = dimensions | {key: invalid}
                config.write_text(json.dumps(broken))
                with self.subTest(key=key, invalid=invalid):
                    self.assertNotEqual(
                        subprocess.run(cmd, capture_output=True).returncode, 0
                    )
            scheduler = dimensions | {
                "workload_kind": "scheduler",
                "ts_ves": "50:50",
                "vector_isa": "AVX2",
                "workers": 2,
                "remote_free_percent": 25,
                "smt": "both-siblings",
            }
            config.write_text(json.dumps(scheduler))
            self.assertEqual(subprocess.run(cmd, capture_output=True).returncode, 0)
            cmd[-1] = "0" * 64
            self.assertNotEqual(subprocess.run(cmd, capture_output=True).returncode, 0)
            cmd[-1] = hashlib.sha256(adapter.read_bytes()).hexdigest()
            del dimensions["workers"]
            config.write_text(json.dumps(dimensions))
            self.assertNotEqual(subprocess.run(cmd, capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
