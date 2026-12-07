import concurrent.futures
import sqlite3
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

import claims


def digest(n):
    return f"{n:064x}"


def attempt(slot, block):
    return {
        "family": "scan",
        "case": "case",
        "load": "load",
        "slot_id": slot,
        "descriptor_sha256": digest(10),
        "effective_block_sha256": [digest(block)],
        "arms": ["fixed", "candidate"],
        "order": "fixed-first",
    }


class ClaimsTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name) / "test.db"
        db = sqlite3.connect(self.path)
        try:
            claims.initialize(db, "store")
        finally:
            db.close()
        self.db = claims.connect(self.path, "store")
        self.addCleanup(lambda: self.db.close())

    def test_atomic_all_slots_and_blocks(self):
        claims.claim(
            self.db,
            digest(1),
            "calibration",
            [attempt("one", 11), attempt("reserve", 12)],
            {0},
            expected_store_id="store",
        )
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(2),
                "held-out",
                [attempt("other", 13), attempt("third", 12)],
                {0},
                expected_store_id="store",
            )
        self.assertEqual(
            self.db.execute("SELECT count(*) FROM claims").fetchone(), (1,)
        )
        claims.claim(
            self.db,
            digest(2),
            "held-out",
            [attempt("other", 13)],
            {0},
            expected_store_id="store",
        )
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(3),
                "held-out",
                [attempt("reserve", 14)],
                {0},
                expected_store_id="store",
            )
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(1),
                "calibration",
                [attempt("new", 15)],
                {0},
                expected_store_id="store",
            )

    def test_cross_phase_slot_and_block_reuse_are_rejected(self):
        claims.claim(
            self.db,
            digest(1),
            "calibration",
            [attempt("one", 11)],
            {0},
            expected_store_id="store",
        )
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(2),
                "held-out",
                [attempt("one", 12)],
                {0},
                expected_store_id="store",
            )
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(2),
                "held-out",
                [attempt("other", 11)],
                {0},
                expected_store_id="store",
            )
        claims.claim(
            self.db,
            digest(2),
            "held-out",
            [attempt("other", 12)],
            {0},
            expected_store_id="store",
        )

    def test_block_multiplicity_is_preserved_but_not_reused(self):
        slot = attempt("one", 11)
        slot["effective_block_sha256"].append(digest(11))
        claims.claim(
            self.db, digest(1), "calibration", [slot], {0}, expected_store_id="store"
        )
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(2),
                "held-out",
                [attempt("two", 11)],
                {0},
                expected_store_id="store",
            )
        handle = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11), digest(11)]
        )
        claims.captured(self.db, handle, digest(30))
        self.assertEqual(
            self.db.execute("SELECT digest FROM blocks ORDER BY position").fetchall(),
            [(digest(11),), (digest(11),)],
        )

    def test_order_must_match_arms(self):
        invalid = attempt("one", 11)
        invalid["order"] = "candidate-first"
        with self.assertRaises(claims.Refused):
            claims.claim(
                self.db,
                digest(1),
                "calibration",
                [invalid],
                {0},
                expected_store_id="store",
            )
        self.assertEqual(
            self.db.execute("SELECT count(*) FROM claims").fetchone(), (0,)
        )

    def test_concurrent_claim(self):
        barrier = threading.Barrier(2)

        def worker(n):
            db = claims.connect(self.path, "store")
            try:
                barrier.wait()
                try:
                    claims.claim(
                        db,
                        digest(n),
                        "calibration",
                        [attempt("slot", n + 20)],
                        {0},
                        expected_store_id="store",
                    )
                    return True
                except claims.Refused:
                    return False
            finally:
                db.close()

        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            result = list(pool.map(worker, (1, 2)))
        self.assertEqual(sorted(result), [False, True])

    def test_started_is_spent_after_interruption(self):
        claims.claim(
            self.db,
            digest(1),
            "calibration",
            [attempt("one", 11)],
            {0},
            expected_store_id="store",
        )
        started = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11)]
        )
        self.db.close()
        self.db = claims.connect(self.path, "store")
        with self.assertRaises(claims.Refused):
            claims.captured(self.db, started, digest(30))
        for arm in ("fixed", "candidate"):
            with self.assertRaises(claims.Refused):
                claims.start(self.db, digest(1), "calibration", 0, arm, [digest(11)])
        self.assertEqual(
            self.db.execute("SELECT arm, capture_sha256 FROM arms").fetchall(),
            [("fixed", None)],
        )

    def test_start_requires_ordered_frozen_blocks_and_phase(self):
        slot = attempt("one", 11)
        slot["effective_block_sha256"].append(digest(12))
        claims.claim(
            self.db, digest(1), "calibration", [slot], {0}, expected_store_id="store"
        )
        for phase, blocks in (
            ("held-out", [digest(11), digest(12)]),
            ("calibration", [digest(12), digest(11)]),
            ("calibration", [digest(11)]),
        ):
            with self.assertRaises(claims.Refused):
                claims.start(self.db, digest(1), phase, 0, "fixed", blocks)
        self.assertEqual(self.db.execute("SELECT count(*) FROM arms").fetchone(), (0,))
        self.db.close()
        self.db = claims.connect(self.path, "store")
        with self.assertRaises(claims.Refused):
            claims.start(
                self.db, digest(1), "calibration", 0, "fixed", [digest(12), digest(11)]
            )
        handle = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11), digest(12)]
        )
        continuation = claims.captured(self.db, handle, digest(30))
        handle = claims.start(
            self.db,
            digest(1),
            "calibration",
            0,
            "candidate",
            [digest(11), digest(12)],
            continuation,
        )
        claims.captured(self.db, handle, digest(31))
        self.assertEqual(
            self.db.execute(
                "SELECT input_commitment FROM arms ORDER BY sequence"
            ).fetchall(),
            [('["' + digest(11) + '","' + digest(12) + '"]',)] * 2,
        )

    def test_second_start_is_spent_after_interruption(self):
        claims.claim(
            self.db,
            digest(1),
            "calibration",
            [attempt("one", 11)],
            {0},
            expected_store_id="store",
        )
        first = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11)]
        )
        continuation = claims.captured(self.db, first, digest(30))
        claims.start(
            self.db,
            digest(1),
            "calibration",
            0,
            "candidate",
            [digest(11)],
            continuation,
        )
        self.db.close()
        self.db = claims.connect(self.path, "store")
        with self.assertRaises(claims.Refused):
            claims.start(
                self.db, digest(1), "calibration", 0, "candidate", [digest(11)]
            )

    def test_reserve_and_incomplete_attempt_block_progress(self):
        claims.claim(
            self.db,
            digest(1),
            "calibration",
            [attempt("one", 11), attempt("reserve", 12), attempt("later", 13)],
            {0, 2},
            expected_store_id="store",
        )
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "calibration", 1, "fixed", [digest(12)])
        first = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11)]
        )
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "calibration", 2, "fixed", [digest(13)])
        continuation = claims.captured(self.db, first, digest(30))
        self.db.close()
        self.db = claims.connect(self.path, "store")
        with self.assertRaises(claims.Refused):
            claims.start(
                self.db,
                digest(1),
                "calibration",
                0,
                "candidate",
                [digest(11)],
                continuation,
            )
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "calibration", 2, "fixed", [digest(13)])

    def test_abrupt_exit_after_each_committed_transition(self):
        script = """
import os, sys
sys.path.insert(0, sys.argv[1])
import claims
from test_claims import attempt, digest
path, boundary = sys.argv[2:]
db = claims.connect(path, "store")
claims.claim(db, digest(1), "calibration", [attempt("one", 11), attempt("later", 12)], {0, 1}, expected_store_id="store")
if boundary == "claim": os._exit(73)
first = claims.start(db, digest(1), "calibration", 0, "fixed", [digest(11)])
if boundary == "first-start": os._exit(73)
continuation = claims.captured(db, first, digest(30))
if boundary == "first-capture": os._exit(73)
second = claims.start(db, digest(1), "calibration", 0, "candidate", [digest(11)], continuation)
if boundary == "second-start": os._exit(73)
claims.captured(db, second, digest(31))
os._exit(73)
"""
        expected = {
            "claim": [],
            "first-start": [("fixed", None)],
            "first-capture": [("fixed", digest(30))],
            "second-start": [("fixed", digest(30)), ("candidate", None)],
            "second-capture": [("fixed", digest(30)), ("candidate", digest(31))],
        }
        for boundary, arms in expected.items():
            with self.subTest(boundary=boundary):
                path = Path(self.directory.name) / (boundary + ".db")
                db = sqlite3.connect(path)
                claims.initialize(db, "store")
                db.close()
                process = subprocess.run(
                    [
                        sys.executable,
                        "-B",
                        "-c",
                        script,
                        str(Path(__file__).parent),
                        str(path),
                        boundary,
                    ],
                    timeout=10,
                    check=False,
                )
                self.assertEqual(process.returncode, 73)
                db = claims.connect(path, "store")
                try:
                    self.assertEqual(
                        db.execute(
                            "SELECT arm, capture_sha256 FROM arms ORDER BY sequence"
                        ).fetchall(),
                        arms,
                    )
                    with self.assertRaises(claims.Refused):
                        claims.claim(
                            db,
                            digest(1),
                            "calibration",
                            [attempt("one", 11)],
                            {0},
                            expected_store_id="store",
                        )
                    if boundary in ("first-start", "first-capture", "second-start"):
                        for ordinal, arm, block in (
                            (0, "fixed", 11),
                            (0, "candidate", 11),
                            (1, "fixed", 12),
                        ):
                            with self.assertRaises(claims.Refused):
                                claims.start(
                                    db,
                                    digest(1),
                                    "calibration",
                                    ordinal,
                                    arm,
                                    [digest(block)],
                                )
                    elif boundary == "second-capture":
                        with self.assertRaises(claims.Refused):
                            claims.start(
                                db, digest(1), "calibration", 0, "fixed", [digest(11)]
                            )
                    else:
                        claims.start(
                            db, digest(1), "calibration", 0, "fixed", [digest(11)]
                        )
                finally:
                    db.close()

    def test_abrupt_exit_inside_write_transactions(self):
        script = """
import os, sys
sys.path.insert(0, sys.argv[1])
import claims
from test_claims import attempt, digest
path, boundary = sys.argv[2:]
db = claims.connect(path, "store")
db.create_function("crash_now", 0, lambda: os._exit(74))
if boundary == "claim":
    db.execute("CREATE TEMP TRIGGER crash AFTER INSERT ON blocks BEGIN SELECT crash_now(); END")
claims.claim(db, digest(1), "calibration", [attempt("one", 11), attempt("later", 12)], {0, 1}, expected_store_id="store")
if boundary == "start":
    db.execute("CREATE TEMP TRIGGER crash AFTER INSERT ON arms BEGIN SELECT crash_now(); END")
first = claims.start(db, digest(1), "calibration", 0, "fixed", [digest(11)])
if boundary == "capture":
    db.execute("CREATE TEMP TRIGGER crash AFTER UPDATE ON arms BEGIN SELECT crash_now(); END")
    claims.captured(db, first, digest(30))
os._exit(75)
"""
        for boundary in ("claim", "start", "capture"):
            with self.subTest(boundary=boundary):
                path = Path(self.directory.name) / ("inside-" + boundary + ".db")
                db = sqlite3.connect(path)
                claims.initialize(db, "store")
                db.close()
                process = subprocess.run(
                    [
                        sys.executable,
                        "-B",
                        "-c",
                        script,
                        str(Path(__file__).parent),
                        str(path),
                        boundary,
                    ],
                    timeout=10,
                    check=False,
                )
                self.assertEqual(process.returncode, 74)
                db = claims.connect(path, "store")
                try:
                    counts = tuple(
                        db.execute("SELECT count(*) FROM " + table).fetchone()[0]
                        for table in ("claims", "attempts", "blocks", "arms")
                    )
                    if boundary == "claim":
                        self.assertEqual(counts, (0, 0, 0, 0))
                        with self.assertRaises(claims.Refused):
                            claims.start(
                                db, digest(1), "calibration", 0, "fixed", [digest(11)]
                            )
                    elif boundary == "start":
                        self.assertEqual(counts, (1, 2, 2, 0))
                        self.assertEqual(
                            db.execute("SELECT count(*) FROM arms").fetchone(), (0,)
                        )
                    else:
                        self.assertEqual(counts, (1, 2, 2, 1))
                        self.assertEqual(
                            db.execute(
                                "SELECT arm, capture_sha256 FROM arms"
                            ).fetchall(),
                            [("fixed", None)],
                        )
                        for ordinal, arm, block in (
                            (0, "fixed", 11),
                            (0, "candidate", 11),
                            (1, "fixed", 12),
                        ):
                            with self.assertRaises(claims.Refused):
                                claims.start(
                                    db,
                                    digest(1),
                                    "calibration",
                                    ordinal,
                                    arm,
                                    [digest(block)],
                                )
                finally:
                    db.close()

    def test_stale_schema_rejected(self):
        self.db.execute("PRAGMA user_version = 1")
        with self.assertRaises(claims.Refused):
            claims.connect(self.path, "store")

    def test_order_and_capture(self):
        claims.claim(
            self.db,
            digest(1),
            "held-out",
            [attempt("one", 11)],
            {0},
            expected_store_id="store",
        )
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "held-out", 0, "candidate", [digest(11)])
        first = claims.start(self.db, digest(1), "held-out", 0, "fixed", [digest(11)])
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "held-out", 0, "candidate", [digest(11)])
        continuation = claims.captured(self.db, first, digest(30))
        with self.assertRaises(claims.Refused):
            claims.captured(self.db, first, digest(31))
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "held-out", 0, "candidate", [digest(12)])
        second = claims.start(
            self.db, digest(1), "held-out", 0, "candidate", [digest(11)], continuation
        )
        claims.captured(self.db, second, digest(31))
        self.assertEqual(
            self.db.execute(
                "SELECT sequence, arm, capture_sha256 FROM arms ORDER BY sequence"
            ).fetchall(),
            [(1, "fixed", digest(30)), (2, "candidate", digest(31))],
        )
        with self.assertRaises(claims.Refused):
            claims.start(self.db, digest(1), "held-out", 0, "fixed", [digest(11)])


if __name__ == "__main__":
    unittest.main()
