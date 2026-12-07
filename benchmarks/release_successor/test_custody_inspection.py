import copy
import sqlite3
import tempfile
import unittest
from pathlib import Path

import claims
import custody_inspection
from test_claims import attempt, digest


class InspectionTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name) / "claims.db"
        db = sqlite3.connect(self.path)
        claims.initialize(db, "store")
        db.close()
        self.db = claims.connect(self.path, "store")
        self.addCleanup(self.db.close)
        self.attempts = [attempt("one", 11), attempt("reserve", 12)]
        claims.claim(
            self.db,
            digest(1),
            "calibration",
            self.attempts,
            {0},
            expected_store_id="store",
        )
        self.observed = [
            {
                "slot_id": a["slot_id"],
                "order": a["order"],
                "descriptor_sha256": a["descriptor_sha256"],
                "fixed_sha256": None,
                "candidate_sha256": None,
            }
            for a in self.attempts
        ]

    def inspect(self, **overrides):
        args = dict(
            store_id="store",
            request_sha256=digest(1),
            phase="calibration",
            attempts=self.attempts,
            primary_ordinals={0},
            observed=self.observed,
        )
        args.update(overrides)
        return custody_inspection.inspect_synthetic(self.path, **args)

    def finish(self):
        first = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11)]
        )
        continuation = claims.captured(self.db, first, digest(30))
        second = claims.start(
            self.db,
            digest(1),
            "calibration",
            0,
            "candidate",
            [digest(11)],
            continuation,
        )
        claims.captured(self.db, second, digest(31))
        self.observed[0].update(fixed_sha256=digest(30), candidate_sha256=digest(31))

    def test_completed_and_unused_reserve_without_mutation(self):
        self.finish()
        before = self.path.read_bytes()
        self.assertEqual(
            self.inspect(), frozenset({(("scan", "case", "load"), "reserve")})
        )
        self.assertEqual(before, self.path.read_bytes())

    def test_partial_and_uncertain_refused(self):
        with self.assertRaises(claims.Refused):
            self.inspect()
        handle = claims.start(
            self.db, digest(1), "calibration", 0, "fixed", [digest(11)]
        )
        with self.assertRaises(claims.Refused):
            self.inspect()
        claims.captured(self.db, handle, digest(30))
        with self.assertRaises(claims.Refused):
            self.inspect()

    def test_started_reserve_is_refused(self):
        self.finish()
        self.db.execute(
            "INSERT INTO arms (request, ordinal, position, arm, input_commitment, capture_sha256) VALUES (?, 1, 0, 'fixed', ?, ?)",
            (digest(1), '["' + digest(12) + '"]', digest(50)),
        )
        self.db.execute(
            "INSERT INTO arms (request, ordinal, position, arm, input_commitment, capture_sha256) VALUES (?, 1, 1, 'candidate', ?, ?)",
            (digest(1), '["' + digest(12) + '"]', digest(51)),
        )
        self.db.commit()
        self.observed[1].update(fixed_sha256=digest(50), candidate_sha256=digest(51))
        with self.assertRaises(claims.Refused):
            self.inspect()

    def test_wrong_independent_evidence_and_binding_refused(self):
        self.finish()
        for overrides in (
            {"store_id": "other"},
            {"phase": "held-out"},
            {"request_sha256": digest(2)},
            {"primary_ordinals": {0, 1}},
        ):
            with self.subTest(overrides=overrides), self.assertRaises(claims.Refused):
                self.inspect(**overrides)
        for field, value in (
            ("fixed_sha256", digest(99)),
            ("slot_id", "wrong"),
            ("order", "candidate-first"),
            ("descriptor_sha256", digest(99)),
        ):
            altered = copy.deepcopy(self.observed)
            altered[0][field] = value
            with self.subTest(field=field), self.assertRaises(claims.Refused):
                self.inspect(observed=altered)
        altered = copy.deepcopy(self.attempts)
        altered[0]["effective_block_sha256"] = [digest(99)]
        with self.assertRaises(claims.Refused):
            self.inspect(attempts=altered)
        altered = copy.deepcopy(self.observed)
        altered[1]["fixed_sha256"] = digest(99)
        with self.assertRaises(claims.Refused):
            self.inspect(observed=altered)


if __name__ == "__main__":
    unittest.main()
