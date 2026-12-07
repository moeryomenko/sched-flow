import copy
import hashlib
import json
import sys
import tempfile
import unittest
from decimal import Decimal
from pathlib import Path

import scoring

benchmarks = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(benchmarks), str(benchmarks / "paired-score")]
import score
from test_whole_arm_score import fixture


def prepare(phase="calibration"):
    with tempfile.TemporaryDirectory() as directory:
        plan, _ = fixture(Path(directory), count=1, repeats=6 if phase == "calibration" else 16,
                          reserves=0 if phase == "calibration" else 2)
    plan["absolute"] = {"work": {"p99": 0.1}}
    cell = dict(family="scan", case=plan["case"], load=plan["load"],
                classes=plan["classes"], objective=plan["objective"],
                geometry=plan["primary"][0]["arm_descriptor"]["geometry"],
                controls=plan["settings"])
    return plan, cell


def check(plan, cell, phase="calibration", synthetic=True):
    raw = json.dumps(plan).encode()
    pin = hashlib.sha256(raw).hexdigest()
    cell = dict(cell, score_plan_sha256=pin)
    return scoring.validate_score_plan(score, raw, pin, cell, phase,
        (cell["family"], cell["case"], cell["load"]), None, synthetic_test=synthetic)


class PlanBindingTest(unittest.TestCase):
    def test_valid_phases_and_decimal(self):
        for phase in ("calibration", "held-out"):
            plan, cell = prepare(phase)
            result = check(plan, cell, phase)
            self.assertEqual(result["absolute"]["work"]["p99"], Decimal("0.1"))
            self.assertIsInstance(result["absolute"]["work"]["p99"], Decimal)

    def test_bad_cell_and_development_plan(self):
        plan, cell = prepare()
        for key in ("case", "load", "classes", "objective", "geometry", "controls"):
            changed = copy.deepcopy(cell)
            changed[key] = None
            with self.subTest(key=key), self.assertRaises(ValueError):
                check(plan, changed)
        with self.assertRaises(ValueError):
            check(plan, cell, synthetic=False)
        plan["primary"].pop()
        with self.assertRaises(ValueError):
            check(plan, cell)

    def test_pins_and_frozen_validator(self):
        plan, cell = prepare()
        plan["primary"][0]["seed"] += 1
        with self.assertRaises(ValueError):
            check(plan, cell)
        with self.assertRaises(ValueError):
            scoring.validate_score_plan(score, b"{}", "0" * 64, {}, "calibration", (), None)


if __name__ == "__main__":
    unittest.main()
