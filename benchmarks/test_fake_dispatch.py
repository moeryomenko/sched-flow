"""Exercise the synthetic dispatch boundary through both CLIs."""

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

from test_whole_arm_score import (
    CLI as SCORE,
    canonical_bytes,
    commitment,
    describe,
    fixture,
)

HANDOFF = Path(__file__).with_name("cohort-handoff") / "handoff.py"


class FakeDispatchTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.store = self.root / "store"
        self.bundle = self.root / "bundle"
        self.owner = self.root / "owner"
        for directory in (self.store, self.bundle, self.owner):
            directory.mkdir(mode=0o700)
        initialized = subprocess.run(
            self.command("init-mock"), capture_output=True, check=True
        )
        self.assertEqual(initialized.stdout, b"")
        # A v1 store can already contain spent state.
        with closing(sqlite3.connect(self.store / "claims.sqlite3")) as db, db:
            self.store_id = db.execute("SELECT store_id FROM custody_store").fetchone()[
                0
            ]
            db.execute(
                "INSERT INTO claims VALUES ('legacy', 'mock-legacy', 'old', '{}', 'complete')"
            )
        self.plan, self.ledgers = self.score_fixture(reserves=1)
        now = time.time_ns()
        self.reservation = {
            "format": "cohort-fake-reservation-v1",
            "id": "mock-booking",
            "not_before_ns": now - 60_000_000_000,
            "expires_ns": now + 60_000_000_000,
        }
        self.build = {
            "format": "cohort-fake-build-v1",
            "revision": "a" * 40,
            "tree": "b" * 40,
        }
        for artifact, payload in (
            ("manifest", b"fake-manifest:mock-manifest\n"),
            ("fixed_binary", b"fake-binary:mock-binary\n"),
            ("candidate_binary", b"fake-binary:mock-binary\n"),
        ):
            path = self.bundle / f"{artifact}.mock"
            path.write_bytes(payload)
            path.chmod(0o600)
            self.build[f"{artifact}_sha256"] = hashlib.sha256(payload).hexdigest()
        self.request = {
            "format": "cohort-fake-dispatch-v1",
            "cohort_id": "mock-whole-arms",
            "reservation_id": self.reservation["id"],
            "reservation_sha256": commitment(self.reservation),
            "build_sha256": commitment(self.build),
            "score_plan_sha256": commitment(self.plan),
            "trace_loss_arm": None,
        }
        self.authority = {
            "format": "cohort-fake-owner-authorization-v1",
            "store_id": self.store_id,
            "request_sha256": None,
        }
        self.write(self.bundle / "ledgers.json", self.ledgers)
        self.write(self.bundle / "score-plan.json", self.plan)
        self.write(self.bundle / "reservation.mock", self.reservation)
        self.write(self.bundle / "build.mock", self.build)
        self.authorize()

    def score_fixture(self, *, reserves):
        plan, index = fixture(self.root, count=2, repeats=5, reserves=reserves)
        ledgers = {
            slot: [
                json.loads(line)["ledger"]
                for line in (self.root / receipt["fixed"]["path"])
                .read_bytes()
                .splitlines()
            ]
            for slot, receipt in index["pairs"].items()
        }
        return plan, ledgers

    def write(self, path, value):
        path.write_bytes(canonical_bytes(value))
        path.chmod(0o600)

    def authorize(self):
        self.authority["request_sha256"] = commitment(self.request)
        self.write(self.bundle / "dispatch.json", self.request)
        self.write(self.owner / "authorization.json", self.authority)

    def command(self, operation="dispatch-fake", *options):
        command = [
            sys.executable,
            "-B",
            str(HANDOFF),
            operation,
            "--store",
            str(self.store),
        ]
        if operation != "init-mock":
            command += [
                "--bundle",
                str(self.bundle),
                "--authorization",
                str(self.owner / "authorization.json"),
                *options,
            ]
        return command

    def dispatch(self, *options, cwd=None):
        return subprocess.run(
            self.command("dispatch-fake", *options), capture_output=True, cwd=cwd
        )

    def query(self, sql):
        with closing(sqlite3.connect(self.store / "claims.sqlite3")) as db:
            return db.execute(sql).fetchall()

    def score(self, index):
        receipts = self.root / "receipts.json"
        self.write(receipts, index)
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(SCORE),
                str(self.bundle / "score-plan.json"),
                str(receipts),
                "--plan-sha256",
                self.request["score_plan_sha256"],
            ],
            capture_output=True,
        )
        self.assertIn(result.returncode, {0, 3}, result.stderr)
        return json.loads(result.stdout)

    def assert_refused(self, result, diagnostic):
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertEqual(result.stdout, b"")
        self.assertIn(diagnostic.encode(), result.stderr)

    def wait_for_fake_pause(self, process):
        deadline = time.monotonic() + 5
        proc_status = Path(f"/proc/{process.pid}/status")
        while "\nState:\tT" not in proc_status.read_text():
            self.assertIsNone(process.poll())
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.01)

    def test_trace_loss_selector_cannot_spend_a_claim_after_the_last_primary_arm(self):
        self.plan, self.ledgers = self.score_fixture(reserves=2)
        self.request["score_plan_sha256"] = commitment(self.plan)
        self.write(self.bundle / "score-plan.json", self.plan)
        self.write(self.bundle / "ledgers.json", self.ledgers)
        database = self.store / "claims.sqlite3"
        unspent = database.read_bytes()

        for invalid in (11, 12, 14, 15, 0, True, 10.0, "10"):
            with self.subTest(selector=invalid):
                self.request["trace_loss_arm"] = invalid
                self.authorize()
                self.assert_refused(self.dispatch(), "trace-loss selector")
                self.assertEqual(list(self.store.iterdir()), [database])
                self.assertEqual(database.read_bytes(), unspent)

        self.request["trace_loss_arm"] = 10
        self.write(self.bundle / "dispatch.json", self.request)
        self.assert_refused(self.dispatch(), "authorization does not match the request")
        self.assertEqual(database.read_bytes(), unspent)
        self.authorize()
        result = self.dispatch()
        self.assertEqual(result.returncode, 0, result.stderr)
        index = json.loads(result.stdout)
        self.assertEqual(set(index["pairs"]), {"p0", "p1", "p2", "p3", "p4", "p6"})
        self.assertEqual(
            self.query(
                "SELECT sequence, input_id, arm FROM arms WHERE status='invalid'"
            ),
            [(10, "p4", "candidate")],
        )
        self.assertEqual(
            self.query(
                "SELECT input_id, arm FROM arms WHERE sequence > 10 ORDER BY sequence"
            ),
            [("p6", "fixed"), ("p6", "candidate")],
        )
        report = self.score(index)
        self.assertIn("candidate: trace-loss", report["primary"][4]["reasons"])
        self.assertEqual(report["reserve"][1]["replaces"], "p4")
        self.assertEqual(report["release_status"], "inconclusive")
        self.assert_refused(self.dispatch(), "already claimed")

    def test_receipts_bind_build_limits_attempts_and_same_order_reserve(self):
        self.request["trace_loss_arm"] = 3  # p1 and its reserve are candidate-first.
        self.authorize()
        result = self.dispatch()
        self.assertEqual(result.returncode, 0, result.stderr)
        index = json.loads(result.stdout)
        report = self.score(index)
        self.assertEqual(report["release_status"], "inconclusive")
        self.assertEqual(report["reserve"][0]["replaces"], "p1")
        persisted = {
            sequence: (json.loads(dispatch), digest)
            for sequence, dispatch, digest in self.query(
                "SELECT sequence, dispatch_json, capture_sha256 FROM fake_arms"
            )
        }
        for ordinal, slot in enumerate(self.plan["primary"] + self.plan["reserve"]):
            for arm in ("fixed", "candidate"):
                source = index["pairs"][slot["id"]][arm]
                payload = Path(source["path"]).read_bytes()
                self.assertEqual(source["sha256"], hashlib.sha256(payload).hexdigest())
                records = [json.loads(line) for line in payload.splitlines()]
                self.assertEqual(len(records), 2)
                for block, record in enumerate(records):
                    self.assertEqual(record["arm"], arm)
                    self.assertEqual(record["ledger"], self.ledgers[slot["id"]][block])
                    info = record["dispatch"]
                    self.assertEqual(
                        persisted[info["sequence"]], (info, source["sha256"])
                    )
                    self.assertEqual(info["build"], self.build)
                    self.assertEqual(info["request_sha256"], commitment(self.request))
                    self.assertEqual(info["score_plan_sha256"], commitment(self.plan))
                    self.assertEqual(
                        info["reservation_sha256"], commitment(self.reservation)
                    )
                    self.assertEqual(info["descriptor_sha256"], slot["ledger_sha256"])
                    self.assertEqual(info["input_id"], slot["id"])
                    self.assertEqual(info["order"], slot["order"])
                    self.assertEqual(info["plan_slot_ordinal"], ordinal)
                    self.assertEqual(info["arm_position"], record["order"].index(arm))
                    self.assertEqual(info["attempt_index"], int(slot["id"] == "p5"))
                    self.assertEqual(
                        info["replaces"], "p1" if slot["id"] == "p5" else None
                    )
        self.assertEqual(
            self.query("SELECT input_id, arm FROM arms ORDER BY sequence LIMIT 6"),
            [
                ("p0", "fixed"),
                ("p0", "candidate"),
                ("p1", "candidate"),
                ("p1", "fixed"),
                ("p5", "candidate"),
                ("p5", "fixed"),
            ],
        )
        self.assertEqual(self.query("SELECT count(*) FROM arms"), [(12,)])
        self.assertEqual(
            self.query("SELECT status FROM claims WHERE plan_sha256='legacy'"),
            [("complete",)],
        )
        self.assert_refused(self.dispatch(cwd=self.bundle), "already claimed")

    def test_nonfirst_block_mutation_is_refused_before_claim_and_in_scorer(self):
        original = self.ledgers["p0"][1]["offers"][0]["deadline_ns"]
        self.ledgers["p0"][1]["offers"][0]["deadline_ns"] += 1
        self.write(self.bundle / "ledgers.json", self.ledgers)
        self.assert_refused(self.dispatch(), "ordered ledger")
        self.assertEqual(self.query("SELECT count(*) FROM attempts"), [(0,)])
        self.ledgers["p0"][1]["offers"][0]["deadline_ns"] = original
        self.write(self.bundle / "ledgers.json", self.ledgers)
        result = self.dispatch()
        self.assertEqual(result.returncode, 0, result.stderr)
        index = json.loads(result.stdout)
        for arm in ("fixed", "candidate"):
            source = index["pairs"]["p0"][arm]
            path = Path(source["path"])
            records = [json.loads(line) for line in path.read_bytes().splitlines()]
            records[1]["ledger"]["offers"][0]["deadline_ns"] += 1
            altered = commitment(records[1]["ledger"])
            records[1]["ledger_sha256"] = altered
            records[1]["raw"]["trace_sha256"] = altered
            payload = b"".join(canonical_bytes(row) + b"\n" for row in records)
            path.write_bytes(payload)
            source["sha256"] = hashlib.sha256(payload).hexdigest()
        self.assertEqual(self.score(index)["primary"][0]["status"], "invalid")

    def test_relabel_and_partial_reuse_cannot_claim_again(self):
        result = self.dispatch()
        self.assertEqual(result.returncode, 0, result.stderr)
        # New input and cohort identities, different exact and effective whole-arm
        # digests, but the first block of each arm remains already spent.
        unstarted = self.query("SELECT input_id FROM attempts WHERE status='unstarted'")
        self.assertEqual(unstarted, [("p5",)])
        self.request["cohort_id"] = "mock-relabeled"
        amended = {}
        for slot in self.plan["primary"] + self.plan["reserve"]:
            ledgers = self.ledgers[slot["id"]]
            ledgers[1]["offers"][0]["deadline_ns"] += 1
            descriptor = slot["arm_descriptor"]
            revised = {
                key: value
                for key, value in descriptor.items()
                if key
                not in ("format", "effective_work_sha256", "ledger_sequence_sha256")
            }
            slot["arm_descriptor"] = describe(**revised, ledgers=ledgers)
            slot["ledger_sha256"] = commitment(slot["arm_descriptor"])
            slot["id"] = "mock-new-" + slot["id"]
            amended[slot["id"]] = ledgers
        self.request["score_plan_sha256"] = commitment(self.plan)
        self.write(self.bundle / "score-plan.json", self.plan)
        self.write(self.bundle / "ledgers.json", amended)
        self.authorize()
        self.assert_refused(self.dispatch(), "already claimed")
        self.assertEqual(self.query("SELECT count(*) FROM attempts"), [(6,)])
        self.assertEqual(self.query("SELECT count(*) FROM claims"), [(2,)])

    def test_kill_spends_the_input_and_duplicate_requests_cannot_redispatch(self):
        with subprocess.Popen(
            self.command("dispatch-fake", "--pause-at", "2"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        ) as process:
            try:
                self.wait_for_fake_pause(process)
                self.assertEqual(
                    self.query("SELECT status FROM arms ORDER BY sequence"),
                    [("valid",), ("started",)],
                )
                self.assertEqual(self.query("SELECT count(*) FROM attempts"), [(6,)])
                self.assert_refused(self.dispatch(), "store is busy")
            finally:
                process.kill()
                process.communicate(timeout=5)
        self.assert_refused(self.dispatch(cwd=self.bundle), "already claimed")
        self.request["cohort_id"] = "mock-alias"
        self.authorize()
        self.assert_refused(self.dispatch(), "already claimed")
        self.assertEqual(self.query("SELECT count(*) FROM arms"), [(2,)])

    def test_reservation_change_before_fake_boundary_keeps_attempt_spent(self):
        with subprocess.Popen(
            self.command("dispatch-fake", "--pause-at", "1"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        ) as process:
            try:
                self.wait_for_fake_pause(process)
                self.assertEqual(self.query("SELECT status FROM arms"), [("started",)])
                self.assertEqual(
                    self.query("SELECT capture_sha256 FROM fake_arms"), [(None,)]
                )
                self.reservation["expires_ns"] += 1
                self.write(self.bundle / "reservation.mock", self.reservation)
                process.send_signal(signal.SIGCONT)
                stdout, stderr = process.communicate(timeout=5)
                self.assert_refused(
                    subprocess.CompletedProcess(
                        process.args, process.returncode, stdout, stderr
                    ),
                    "reservation pin",
                )
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=5)
        self.assertEqual(self.query("SELECT status FROM arms"), [("interrupted",)])
        self.assertFalse(list(self.store.glob("*.ndjson")))
        self.reservation["expires_ns"] -= 1
        self.write(self.bundle / "reservation.mock", self.reservation)
        self.assert_refused(self.dispatch(), "already claimed")

    def test_stale_reservation_build_and_authority_fail_closed(self):
        self.reservation["expires_ns"] -= 70_000_000_000
        self.write(self.bundle / "reservation.mock", self.reservation)
        self.assert_refused(self.dispatch(), "reservation pin")
        self.request["reservation_sha256"] = commitment(self.reservation)
        self.authorize()
        self.assert_refused(self.dispatch(), "reservation is not current")
        self.reservation["expires_ns"] += 70_000_000_000
        self.write(self.bundle / "reservation.mock", self.reservation)
        self.request["reservation_sha256"] = commitment(self.reservation)
        self.authorize()
        binary = self.bundle / "candidate_binary.mock"
        binary.write_bytes(b"fake-binary:mock-different\n")
        self.assert_refused(self.dispatch(), "build artifact mismatch")
        binary.write_bytes(b"fake-binary:mock-binary\n")
        self.build["tree"] = "e" * 40
        self.write(self.bundle / "build.mock", self.build)
        self.assert_refused(self.dispatch(), "build pin")
        self.authority["store_id"] = "0" * 32
        self.write(self.owner / "authorization.json", self.authority)
        self.assert_refused(self.dispatch(), "authorization")
        self.assertEqual(self.query("SELECT count(*) FROM attempts"), [(0,)])

    def test_frozen_plan_rejects_changes_to_limits_and_arm_settings(self):
        for field in ("drain_budget_ns", "capacity_bytes", "contrast"):
            with self.subTest(field=field):
                revised = self.plan | {field: "different"}
                self.write(self.bundle / "score-plan.json", revised)
                self.assert_refused(self.dispatch(), "score plan pin")
        self.assertEqual(self.query("SELECT count(*) FROM attempts"), [(0,)])

    def test_no_release_or_command_option_and_no_native_ledger_open(self):
        self.assert_refused(
            self.dispatch("--command", "/bin/false"), "invalid arguments"
        )
        self.plan["adapter"] = "native-blocks"
        self.request["score_plan_sha256"] = commitment(self.plan)
        self.write(self.bundle / "score-plan.json", self.plan)
        self.authorize()
        ledger_path = self.bundle / "ledgers.json"
        ledger_path.unlink()
        os.mkfifo(ledger_path, 0o600)
        self.assert_refused(self.dispatch(), "only synthetic blocks")
        self.assertEqual(self.query("SELECT count(*) FROM arms"), [(0,)])
