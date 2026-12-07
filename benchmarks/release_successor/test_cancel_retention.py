import copy
import hashlib
import json
import unittest

import cancel_retention
from pressure_replay import _expected_witness


def digest(value):
    return hashlib.sha256(value).hexdigest()


class CancelRetentionTest(unittest.TestCase):
    def setUp(self):
        rows = [
            f"{i} {i * 10} {'target' if i % 2 == 0 else 'background'} 0 0 1"
            for i in range(18)
        ]
        self.wire = (
            "cancel-successor-v1 15 0 0 0 18\n" + "\n".join(rows) + "\n"
        ).encode()
        self.capture = {
            "workload": "cancel",
            "input_witness": _expected_witness(self.wire.decode()),
            "retention_witness": {
                "format": "cancel-retention-v1",
                "initial_ns": -10,
                "initial_retained_bytes": 0,
                "final_ns": 30,
                "final_retained_bytes": 0,
                "transitions": [
                    dict(
                        id=0, before_ns=-5, after_ns=-4, before_bytes=0, after_bytes=64
                    ),
                    dict(id=0, before_ns=5, after_ns=6, before_bytes=64, after_bytes=0),
                ],
            },
        }

    def check(self, capture=None, cutoff=15):
        data = json.dumps(capture or self.capture).encode()
        return cancel_retention.validate(
            self.wire, digest(self.wire), data, digest(data), cutoff
        )

    def test_exact_and_ambiguous(self):
        self.assertEqual(self.check(), 64)
        witness = self.capture["retention_witness"]
        witness["transitions"][0].update(before_ns=-2, after_ns=1)
        witness["transitions"][1].update(before_ns=-1, after_ns=2)
        # Overlapping brackets cannot establish ordered transitions.
        with self.assertRaises(ValueError):
            self.check()
        witness["transitions"][0].update(before_ns=-3, after_ns=-2)
        witness["transitions"][1].update(before_ns=-1, after_ns=1)
        self.assertIsNone(self.check())
        witness["transitions"][1].update(before_ns=-2, after_ns=-1)
        self.assertEqual(self.check(), 0)
        witness["transitions"][0].update(before_ns=14, after_ns=16)
        witness["transitions"][1].update(before_ns=17, after_ns=18)
        self.assertIsNone(self.check())

    def test_reject_incomplete_or_altered(self):
        for change in (
            "missing",
            "wrong_bytes",
            "wrong_id",
            "nonzero_final",
            "wrong_input",
            "late_initial",
            "early_final",
        ):
            candidate = copy.deepcopy(self.capture)
            witness = candidate["retention_witness"]
            if change == "missing":
                witness["transitions"].pop()
            if change == "wrong_bytes":
                witness["transitions"][0]["after_bytes"] = 63
            if change == "wrong_id":
                witness["transitions"][0]["id"] = 2
            if change == "nonzero_final":
                witness["final_retained_bytes"] = 1
            if change == "late_initial":
                witness["initial_ns"] = 1
            if change == "early_final":
                witness["final_ns"] = 14
            if change == "wrong_input":
                candidate["input_witness"]["cutoff_ns"] = 16
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.check(candidate)
        with self.assertRaises(ValueError):
            self.check(cutoff=16)
        with self.assertRaises(ValueError):
            cancel_retention.validate(b"x" * 65537, "", b"{}", "", 15)


if __name__ == "__main__":
    unittest.main()
