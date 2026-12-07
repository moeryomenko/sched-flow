import copy
import hashlib
import json
import unittest
from unittest.mock import patch

import smt_matrix
import smt_payload
from test_smt_arm import data
from test_smt_block import raw


def cell(offset, phase, case):
    plan, limits, contrast, pins, captures, budget = data()
    count = 18 if phase == "held-out" else 6
    templates = (
        copy.deepcopy(plan["slots"][0]),
        copy.deepcopy(pins[0]),
        copy.deepcopy(captures[0]),
    )
    plan.update(phase=phase, cell=["saturated-smt", case, "nominal"], slots=[])
    pins, captures = [], []
    for i in range(count):
        slot, pin, capture = copy.deepcopy(templates)
        identity = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        for entry in (slot, pin, capture):
            entry.update(identity)
        controls = slot["blocks"][0]["controls"]
        controls["steps"] = 25 + offset + i
        for arm in ("fixed", "candidate"):
            rows = [json.loads(line) for line in capture["arms"][arm][0].splitlines()]
            rows[0]["steps"] = controls["steps"]
            rows[2]["measured_units"] = controls["steps"]
            payload = smt_payload.payload(controls, 0, 1)
            rows[2].update(
                payload_input=payload["input"], payload_output=payload["output"]
            )
            blob = raw(rows)
            capture["arms"][arm][0] = blob
            pin["arms"][arm][0] = hashlib.sha256(blob).hexdigest()
        plan["slots"].append(slot)
        pins.append(pin)
        captures.append(capture)
    limits.update(
        blocks=18,
        offers=18,
        duration_ns=36_000_000_036,
        file_bytes=180000,
        record_bytes=180000,
    )
    budget.update(bytes=360000, records=300)
    return {
        "plan": plan,
        "contrast": contrast,
        "pins": pins,
        "captures": captures,
        "budget": budget,
    }, limits


def fixture():
    a, limits = cell(0, "calibration", "a")
    b, _ = cell(100, "held-out", "b")
    cells = [a, b]
    expected = [
        {"phase": item["plan"]["phase"], "cell": item["plan"]["cell"][:]}
        for item in cells
    ]
    return expected, cells, limits, {"bytes": 720000, "records": 600}


class MatrixTest(unittest.TestCase):
    def test_valid_synthetic_full_replay(self):
        result = smt_matrix.assemble(*fixture())
        self.assertEqual([len(c["slots"]) for c in result["cells"]], [6, 18])
        self.assertEqual(
            result["cells"][1]["slots"][17]["arms"]["candidate"]["blocks"][0][
                "payload"
            ]["checked"],
            1,
        )

    def test_same_slot_multiplicity_is_preserved(self):
        expected, cells, limits, budget = fixture()
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            limits[key] *= 2
        for key in budget:
            budget[key] *= 2
        for cell in cells:
            cell["plan"]["geometry"]["blocks"] = 2
            for key in cell["budget"]:
                cell["budget"][key] *= 2
            for slot, pinned, captured in zip(
                cell["plan"]["slots"], cell["pins"], cell["captures"]
            ):
                slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
                for arm in ("fixed", "candidate"):
                    pinned["arms"][arm].append(pinned["arms"][arm][0])
                    captured["arms"][arm].append(captured["arms"][arm][0])
        result = smt_matrix.assemble(expected, cells, limits, budget)
        self.assertEqual(
            len(result["cells"][0]["slots"][0]["arms"]["fixed"]["blocks"]), 2
        )

    def test_reuse_rejected_across_phase_or_cell(self):
        for phase_only in (True, False):
            args = list(fixture())
            first, second = args[1]
            if phase_only:
                second["plan"]["cell"] = first["plan"]["cell"][:]
            else:
                second["plan"]["phase"] = "calibration"
                second["plan"]["slots"] = second["plan"]["slots"][:6]
                second["pins"] = second["pins"][:6]
                second["captures"] = second["captures"][:6]
            args[0][1] = {
                "phase": second["plan"]["phase"],
                "cell": second["plan"]["cell"][:],
            }
            controls = second["plan"]["slots"][0]["blocks"][0]["controls"]
            controls.update(steps=25, seed=100)
            with self.subTest(phase_only=phase_only), patch(
                "smt_block.verified_block"
            ) as decoder:
                with self.assertRaisesRegex(ValueError, "reused"):
                    smt_matrix.assemble(*args)
                decoder.assert_not_called()

    def test_all_refusals_precede_decoder(self):
        def duplicate_work(args):
            controls = args[1][1]["plan"]["slots"][0]["blocks"][0]["controls"]
            controls.update(steps=25, seed=100)

        def duplicate_bytes(args):
            source, target = args[1]
            target["pins"][0]["arms"]["fixed"][0] = source["pins"][0]["arms"]["fixed"][
                0
            ]
            target["captures"][0]["arms"]["fixed"][0] = source["captures"][0]["arms"][
                "fixed"
            ][0]

        for mutate in (
            duplicate_work,
            duplicate_bytes,
            lambda a: a[0].reverse(),
            lambda a: a[1][1]["pins"].pop(),
            lambda a: a[3].update(bytes=1),
            lambda a: a[3].update(records=1),
        ):
            args = list(fixture())
            mutate(args)
            with self.subTest(mutate=mutate), patch(
                "smt_block.verified_block"
            ) as decoder:
                with self.assertRaises(ValueError):
                    smt_matrix.assemble(*args)
                decoder.assert_not_called()


if __name__ == "__main__":
    unittest.main()
