from copy import deepcopy
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


TRIAL = Path(__file__).parent / "cpu-workloads" / "smt_trials.py"


class IntegratedSmtTests(unittest.TestCase):
    def cli(self, *args):
        return subprocess.run(
            [sys.executable, "-B", str(TRIAL), *map(str, args)],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )

    def audit(self, document, path):
        path.write_text(json.dumps(document))
        return self.cli("audit", path)

    def test_native_receipt_round_trip_and_mutants(self):
        binary = os.environ.get("SCHED_FLOW_SMT_BINARY")
        cpu = os.environ.get("SCHED_FLOW_SMT_CPU")
        peer = os.environ.get("SCHED_FLOW_SMT_SIBLING_CPU")
        coordinator = os.environ.get("SCHED_FLOW_SMT_COORDINATOR_CPU")
        if not (binary and cpu and peer and coordinator):
            self.skipTest("set integrated SMT binary and three CPU IDs")
        capture = self.cli(
            "run",
            binary,
            "--cpu",
            cpu,
            "--sibling-cpu",
            peer,
            "--coordinator-cpu",
            coordinator,
        )
        self.assertEqual(capture.returncode, 0, capture.stderr)
        receipt = json.loads(capture.stdout)
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "pair.json"
            result = self.audit(receipt, path)
            self.assertEqual(result.returncode, 0, result.stderr)
            audit = json.loads(result.stdout)
            self.assertEqual(audit["status"], "development-observed")
            self.assertEqual(audit["contrast"], {"core_permits": [1, 2]})

            candidate = receipt["candidate"]
            changes = (
                ("repeat", ("candidate",), receipt["fixed"]),
                ("topology", ("candidate", "topology", "llc", "bytes"), 8),
                (
                    "placement",
                    ("candidate", "native", "events", 0, "cpu"),
                    int(coordinator),
                ),
                ("backing", ("candidate", "native", "runtime_backing_bytes"), 1),
                (
                    "boot",
                    ("candidate", "boot_id"),
                    "11111111-1111-1111-1111-111111111111",
                ),
                ("binary", ("candidate", "binary_sha256"), "1" * 64),
                ("workload", ("candidate", "native", "elements"), 1),
                ("unexercised", ("candidate", "native", "active_permits"), 1),
                ("result", ("candidate", "native", "events", 0, "sum"), 1),
                ("missing offer", ("candidate", "native", "events"), []),
                ("order", ("fixed", "end_ns"), candidate["end_ns"]),
            )
            for field, selectors, value in changes:
                with self.subTest(field=field):
                    bad = deepcopy(receipt)
                    node = bad
                    for key in selectors[:-1]:
                        node = node[key]
                    node[selectors[-1]] = value
                    tested = self.audit(bad, path)
                    self.assertEqual(
                        tested.returncode, 2, tested.stdout + tested.stderr
                    )

            path.write_text('{"fixed":{},"fixed":{},"candidate":{}}')
            duplicate = self.cli("audit", path)
            self.assertEqual(
                duplicate.returncode, 2, duplicate.stdout + duplicate.stderr
            )
            self.assertIn("duplicate JSON member", duplicate.stderr)

    def test_missing_receipt_fails_closed(self):
        with tempfile.TemporaryDirectory() as work:
            result = self.audit(
                {"fixed": {}, "candidate": {}}, Path(work) / "pair.json"
            )
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("unexpected receipt fields", result.stderr)


if __name__ == "__main__":
    unittest.main()
