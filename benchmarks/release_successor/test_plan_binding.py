import copy
import hashlib
import json
import runpy
import sys
import tempfile
import unittest
from decimal import Decimal
from pathlib import Path
from types import SimpleNamespace

import scoring

benchmarks = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(benchmarks), str(benchmarks / "paired-score")]
import score
from test_whole_arm_score import fixture
from native_blocks import ADAPTERS, prepare as prepare_ledger
from sample_design import geometry
from whole_arm_descriptor import commitment, describe
from whole_arms import block_seeds


def prepare(phase="calibration"):
    with tempfile.TemporaryDirectory() as directory:
        plan, _ = fixture(
            Path(directory),
            count=1,
            repeats=6 if phase == "calibration" else 16,
            reserves=0 if phase == "calibration" else 2,
        )
    plan["absolute"] = {"work": {"p99": 0.1}}
    cell = dict(
        family="scan",
        case=plan["case"],
        load=plan["load"],
        classes=plan["classes"],
        objective=plan["objective"],
        geometry=plan["primary"][0]["arm_descriptor"]["geometry"],
        controls=plan["settings"],
    )
    return plan, cell


def native_plan(phase):
    area = geometry("file", "nominal", None, None)
    design = dict(
        fixture="file",
        blocks=1,
        cutoff_ns=area["cutoff_ns"],
        offers_per_block=6,
        cache=None,
        working_set=None,
        target_llc_bytes=None,
        elements=None,
    )
    controls = dict(
        deadline_ns=4_000_000, cache=None, working_set=None, target_llc_bytes=None
    )
    build = dict(revision="1" * 40, tree="2" * 40, manifest_sha256="3" * 64)
    arms = {
        name: dict(binary_sha256="4" * 64, requested=value, effective={"policy": value})
        for name, value in (("fixed", "base"), ("candidate", "test"))
    }
    plan = dict(
        format="paired-score-plan-v1",
        case="file",
        load="nominal",
        adapter="native-blocks",
        classes=["file"],
        offers_per_class={"file": 6},
        drain_budget_ns=50,
        capacity_bytes=120,
        progress_budget_ns={"file": 51_000},
        settings=controls,
        contrast=dict(field="policy", fixed="base", candidate="test"),
        objective=dict(kind="guardrails", targets=[]),
        absolute={},
        primary=[],
        reserve=[],
    )
    args = SimpleNamespace(
        fixture="file",
        count=6,
        cutoff_ns=None,
        elements=8192,
        deadline_ns=4_000_000,
        load="nominal",
        timeout_control=False,
        no_observers=False,
    )
    adapter = runpy.run_path(str(benchmarks / ADAPTERS["file"]))
    primary = 6 if phase == "calibration" else 16
    for pair in range(primary + (0 if phase == "calibration" else 2)):
        seed = next(block_seeds(pair, pair, 1))
        ledger, _ = prepare_ledger(args, adapter, area, seed, seed)
        order = "candidate-first" if pair % 2 else "fixed-first"
        descriptor = describe(
            adapter="native-blocks",
            case="file",
            load="nominal",
            pair=pair,
            order=order,
            master=pair,
            geometry=design,
            controls=controls,
            build=build,
            arms=arms,
            ledgers=[ledger],
        )
        slot = dict(
            id=f"p{pair}",
            seed=seed,
            order=order,
            ledger_sha256=commitment(descriptor),
            arm_descriptor=descriptor,
        )
        plan["primary" if pair < primary else "reserve"].append(slot)
    cell = dict(
        family="file",
        case="file",
        load="nominal",
        classes=plan["classes"],
        objective=plan["objective"],
        geometry=design,
        controls=controls,
    )
    return plan, cell, build


def check(plan, cell, phase="calibration", synthetic=True, build=None):
    raw = json.dumps(plan).encode()
    pin = hashlib.sha256(raw).hexdigest()
    cell = dict(cell, score_plan_sha256=pin)
    return scoring.validate_score_plan(
        score,
        raw,
        pin,
        cell,
        phase,
        (cell["family"], cell["case"], cell["load"]),
        build,
        synthetic_test=synthetic,
    )


class PlanBindingTest(unittest.TestCase):
    def test_valid_phases_and_decimal(self):
        for phase in ("calibration", "held-out"):
            plan, cell = prepare(phase)
            result = check(plan, cell, phase)
            self.assertEqual(result["absolute"]["work"]["p99"], Decimal("0.1"))
            self.assertIsInstance(result["absolute"]["work"]["p99"], Decimal)

    def test_native_plans_and_independent_pins(self):
        for phase in ("calibration", "held-out"):
            with self.subTest(phase=phase):
                plan, cell, build = native_plan(phase)
                score.validate_plan(plan)
                self.assertEqual(
                    check(plan, cell, phase, synthetic=False, build=build), plan
                )
                wrong_build = dict(build, manifest_sha256="5" * 64)
                with self.assertRaises(ValueError):
                    check(plan, cell, phase, synthetic=False, build=wrong_build)
                raw = json.dumps(plan).encode()
                with self.assertRaises(ValueError):
                    scoring.validate_score_plan(
                        score,
                        raw,
                        "0" * 64,
                        dict(cell, score_plan_sha256="0" * 64),
                        phase,
                        (cell["family"], cell["case"], cell["load"]),
                        build,
                    )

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
            scoring.validate_score_plan(
                score, b"{}", "0" * 64, {}, "calibration", (), None
            )


if __name__ == "__main__":
    unittest.main()
