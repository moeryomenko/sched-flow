import hashlib
import json
import os
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import closing
from pathlib import Path

CLI = Path(__file__).resolve().with_name("cohort-handoff") / "handoff.py"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def input_pin(number):
    return {
        "input_id": f"mock-input-{number}",
        "input_sha256": digest(f"synthetic input {number}".encode()),
    }


class CohortHandoffTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.store = self.root / "custody"
        self.bundle = self.root / "bundle"
        self.other_cwd = self.root / "other-cwd"
        for directory in (self.store, self.bundle, self.other_cwd):
            directory.mkdir(mode=0o700)
        self.pins = self.root / "pins.json"
        artifacts = {
            "fixed_binary": b"synthetic fixed",
            "candidate_binary": b"synthetic candidate",
            "manifest": b"synthetic approved manifest",
            "reservation": b"synthetic reserved slot",
        }
        for name, data in artifacts.items():
            self.write_private(self.bundle / f"{name}.mock", data)
        self.plan = {
            "schema": "cohort-handoff-mock-v1",
            "binding": {
                "candidate_revision": "a" * 40,
                "cohort_id": "mock-cohort-1",
                "reservation_id": "mock-slot-1",
                **{f"{name}_sha256": digest(data) for name, data in artifacts.items()},
            },
            "groups": [
                {
                    "case_id": "mock-case-1",
                    "load_id": "mock-load-1",
                    "match_sha256": "b" * 64,
                    "pairs": [
                        {"primary": input_pin(0), "reserves": [input_pin(5)]},
                        {"primary": input_pin(1), "reserves": [input_pin(6)]},
                        *(
                            {"primary": input_pin(number), "reserves": []}
                            for number in range(2, 5)
                        ),
                    ],
                }
            ],
        }
        self.assert_exit(self.invoke("init-mock"), 0)
        self.store_id = self.rows("SELECT store_id FROM custody_store")[0][0]
        self.write_plan()

    def write_private(self, path, data):
        path.touch(mode=0o600)
        path.write_bytes(data)

    def write_plan(self):
        self.plan["binding"]["cohort_sha256"] = digest(canonical(self.plan["groups"]))
        data = canonical(self.plan)
        self.write_private(self.bundle / "plan.json", data)
        self.write_private(
            self.pins,
            canonical(
                {
                    "store_id": self.store_id,
                    "plan_sha256": digest(data),
                    "binding": self.plan["binding"],
                }
            ),
        )

    def command(self, operation, *mock_flags):
        command = [
            sys.executable,
            "-B",
            str(CLI),
            operation,
            "--store",
            str(self.store),
        ]
        if operation != "init-mock":
            command.extend(
                (
                    "--bundle",
                    str(self.bundle),
                    "--pins",
                    str(self.pins),
                    *mock_flags,
                )
            )
        return command

    def invoke(self, operation="run-mock", *mock_flags, cwd=None):
        return subprocess.run(
            self.command(operation, *mock_flags),
            cwd=cwd or self.root,
            check=False,
            capture_output=True,
            text=True,
            timeout=5,
        )

    def assert_exit(self, result, code):
        self.assertEqual(result.returncode, code, result.stderr)
        for output in (result.stdout, result.stderr):
            self.assertNotIn("mock-input-", output)
            self.assertNotIn("mock-cohort-", output)
            self.assertNotIn(str(self.root), output)

    def rows(self, query):
        database = self.store / "claims.sqlite3"
        with closing(
            sqlite3.connect(f"{database.as_uri()}?mode=ro", uri=True)
        ) as connection:
            return connection.execute(query).fetchall()

    def arms(self):
        return self.rows("SELECT input_id, arm, status FROM arms ORDER BY sequence")

    def start_paused(self, expected_arms):
        worker = subprocess.Popen(
            self.command("run-mock", "--mock-pause-at", str(expected_arms)),
            cwd=self.root,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        def finish():
            if worker.poll() is None:
                worker.kill()
            worker.communicate(timeout=5)

        self.addCleanup(finish)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and worker.poll() is None:
            arms = self.arms()
            if len(arms) == expected_arms and arms[-1][2] == "started":
                return worker
            time.sleep(0.01)
        self.fail("mock worker never reached the durable arm boundary")

    def test_completed_pairs_are_ordered_and_duplicate_cannot_open_from_other_cwd(self):
        self.assert_exit(self.invoke(), 0)
        self.assertEqual(self.rows("SELECT status FROM claims"), [("complete",)])
        self.assertEqual(
            self.arms(),
            [
                (f"mock-input-{index}", arm, "valid")
                for index in range(5)
                for arm in (
                    ("fixed", "candidate") if index % 2 == 0 else ("candidate", "fixed")
                )
            ],
        )
        self.assert_exit(self.invoke(cwd=self.other_cwd), 2)
        self.assert_exit(self.invoke("resume-mock"), 2)
        self.assertEqual(len(self.arms()), 10)

    def test_live_claim_excludes_concurrent_run_and_resume_from_other_cwd(self):
        worker = self.start_paused(1)
        self.assert_exit(self.invoke(cwd=self.other_cwd), 2)
        self.assert_exit(self.invoke("resume-mock", cwd=self.other_cwd), 2)
        worker.send_signal(signal.SIGTERM)
        stdout, stderr = worker.communicate(timeout=5)
        self.assert_exit(
            subprocess.CompletedProcess([], worker.returncode, stdout, stderr), 2
        )
        self.assert_exit(self.invoke("resume-mock", cwd=self.other_cwd), 0)
        self.assertEqual(
            self.arms()[:3],
            [
                ("mock-input-0", "fixed", "interrupted"),
                ("mock-input-5", "fixed", "valid"),
                ("mock-input-5", "candidate", "valid"),
            ],
        )

    def test_two_processes_racing_for_a_fresh_claim_have_one_winner(self):
        command = self.command("run-mock")
        with (
            subprocess.Popen(
                command,
                cwd=self.root,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            ) as first,
            subprocess.Popen(
                command,
                cwd=self.other_cwd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            ) as second,
        ):
            results = []
            for worker in (first, second):
                stdout, stderr = worker.communicate(timeout=5)
                results.append(
                    subprocess.CompletedProcess(
                        command, worker.returncode, stdout, stderr
                    )
                )
        self.assertEqual(sorted(result.returncode for result in results), [0, 2])
        self.assertEqual(self.rows("SELECT status FROM claims"), [("complete",)])
        self.assertEqual(len(self.arms()), 10)

    def test_killed_mid_pair_never_replays_even_after_restart(self):
        worker = self.start_paused(2)
        worker.kill()
        worker.communicate(timeout=5)
        self.assert_exit(self.invoke(cwd=self.other_cwd), 2)
        self.assertEqual(
            self.arms(),
            [
                ("mock-input-0", "fixed", "valid"),
                ("mock-input-0", "candidate", "started"),
            ],
        )
        original_pins = self.pins.read_bytes()
        self.pins.write_bytes(b"{}")
        self.assert_exit(self.invoke("resume-mock"), 2)
        self.assertEqual(self.arms()[-1], ("mock-input-0", "candidate", "started"))
        self.pins.write_bytes(original_pins)
        self.assert_exit(self.invoke("resume-mock"), 0)
        self.assertEqual(
            self.arms()[:4],
            [
                ("mock-input-0", "fixed", "valid"),
                ("mock-input-0", "candidate", "interrupted"),
                ("mock-input-5", "fixed", "valid"),
                ("mock-input-5", "candidate", "valid"),
            ],
        )

    def test_invalid_pair_uses_only_declared_reserve_then_stops_when_exhausted(self):
        self.assert_exit(self.invoke("run-mock", "--mock-invalid-all"), 2)
        self.assertEqual(self.rows("SELECT status FROM claims"), [("exhausted",)])
        self.assertEqual(
            self.arms(),
            [
                ("mock-input-0", "fixed", "invalid"),
                ("mock-input-0", "candidate", "invalid"),
                ("mock-input-5", "fixed", "invalid"),
                ("mock-input-5", "candidate", "invalid"),
            ],
        )
        self.assert_exit(self.invoke("resume-mock"), 2)

    def test_candidate_first_pair_replacement_keeps_exact_order(self):
        self.assert_exit(self.invoke("run-mock", "--mock-invalid-at", "3"), 0)
        self.assertEqual(
            self.arms()[2:6],
            [
                ("mock-input-1", "candidate", "invalid"),
                ("mock-input-1", "fixed", "valid"),
                ("mock-input-6", "candidate", "valid"),
                ("mock-input-6", "fixed", "valid"),
            ],
        )

    def test_same_pins_cannot_open_another_initialized_store(self):
        self.assert_exit(self.invoke(), 0)
        self.store = self.root / "other-store"
        self.store.mkdir(mode=0o700)
        self.assert_exit(self.invoke("init-mock"), 0)
        self.assert_exit(self.invoke(), 2)
        self.assertEqual(self.rows("SELECT count(*) FROM claims"), [(0,)])

    def test_missing_database_does_not_create_new_claim_history(self):
        database = self.store / "claims.sqlite3"
        database.rename(self.store / "preserved.sqlite3")
        self.assert_exit(self.invoke(), 2)
        self.assert_exit(self.invoke("resume-mock"), 2)
        self.assertFalse(database.exists())

    def test_different_cohort_cannot_relabel_claimed_input_bytes(self):
        self.assert_exit(self.invoke(), 0)
        self.plan["binding"]["cohort_id"] = "mock-cohort-2"
        primary = self.plan["groups"][0]["pairs"][0]["primary"]
        primary["input_id"] = "mock-renamed-input"
        self.write_plan()
        self.assert_exit(self.invoke(), 2)
        self.assertEqual(self.rows("SELECT count(*) FROM claims"), [(1,)])

    def test_malformed_or_mismatched_pin_fails_before_claim(self):
        original_pins = self.pins.read_bytes()
        for key in self.plan["binding"]:
            with self.subTest(key=key):
                pins = json.loads(original_pins)
                pins["binding"][key] += "0"
                self.pins.write_bytes(canonical(pins))
                self.assert_exit(self.invoke(), 2)
        self.pins.write_bytes(b'{"plan_sha256":0,' + original_pins[1:])
        self.assert_exit(self.invoke(), 2)
        self.pins.write_bytes(original_pins)
        for path in self.bundle.glob("*.mock"):
            with self.subTest(artifact=path.name):
                original_data = path.read_bytes()
                path.write_bytes(b"changed")
                self.assert_exit(self.invoke(), 2)
                path.write_bytes(original_data)
        self.plan["groups"][0]["pairs"].pop()
        self.write_plan()
        self.assert_exit(self.invoke(), 2)
        self.assertEqual(self.rows("SELECT count(*) FROM claims"), [(0,)])

    def test_insecure_paths_and_caller_commands_are_refused(self):
        self.pins.chmod(0o644)
        self.assert_exit(self.invoke(), 2)
        self.pins.chmod(0o600)
        os.chmod(self.store, 0o755)
        self.assert_exit(self.invoke(), 2)
        os.chmod(self.store, 0o700)
        self.assert_exit(self.invoke("run-mock", "--mock-pause-at", str(self.root)), 2)
        self.assert_exit(self.invoke("run-release"), 2)
        self.assertEqual(self.rows("SELECT count(*) FROM claims"), [(0,)])
        self.assertEqual((self.store / "claims.sqlite3").stat().st_mode & 0o777, 0o600)


if __name__ == "__main__":
    unittest.main()
