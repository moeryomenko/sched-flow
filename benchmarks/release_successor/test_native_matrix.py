import copy
import hashlib
import os
import runpy
import unittest
from unittest.mock import patch

import native_matrix
import pressure_matrix
import smt_matrix
from test_smt_matrix import cell as smt_cell
from test_pressure_arm import data as pressure_data, BENCH, native_blocks, native_policy


def inputs(native=False):
    smt, limits = smt_cell(0, "calibration", "scalar")
    plan, p_limits, pins, captures, budget, controls = pressure_data(
        "memory", native=native
    )
    pressure = dict(
        plan=plan, pins=pins, captures=captures, budget=budget, policy_controls=controls
    )
    limits = {key: max(value, p_limits[key]) for key, value in limits.items()}
    cells = [smt, pressure]
    expected = [
        dict(phase=c["plan"]["phase"], cell=c["plan"]["cell"][:]) for c in cells
    ]
    return [expected, cells, limits, dict(bytes=20_000_000, smt_records=1000)]


def assemble(args):
    module = runpy.run_path(str(BENCH / "pressure-workloads" / "workloads.py"))
    return native_matrix.assemble(
        *args, pressure=module, native_blocks=native_blocks, native_policy=native_policy
    )


class NativeMatrixTest(unittest.TestCase):
    def test_synthetic_mixed_order(self):
        with patch("pressure_replay.bind", return_value={}) as pressure:
            result = assemble(inputs())
        self.assertEqual(
            [x["cell"][0] for x in result["cells"]], ["saturated-smt", "memory"]
        )
        self.assertEqual(
            result["cells"][0]["slots"][0]["arms"]["fixed"]["blocks"][0]["payload"][
                "checked"
            ],
            1,
        )
        self.assertEqual(pressure.call_count, 12)

    def test_late_failure_before_any_decoder(self):
        def cross_family_bytes(args):
            a, b = args[1]
            blob = a["captures"][0]["arms"]["fixed"][0]
            b["captures"][0]["arms"]["fixed"][0] = blob
            b["pins"][0]["arms"]["fixed"][0] = hashlib.sha256(blob).hexdigest()

        for mutate in (
            cross_family_bytes,
            lambda a: a[1][1]["pins"][5]["arms"]["candidate"].__setitem__(0, "0" * 64),
            lambda a: a[1][1]["plan"]["cell"].__setitem__(0, "unknown"),
            lambda a: a[3].update(bytes=1),
            lambda a: a[3].update(smt_records=1),
            lambda a: a[0].reverse(),
        ):
            args = inputs()
            mutate(args)
            with self.subTest(mutate=mutate), patch(
                "pressure_replay.bind"
            ) as pressure, patch("smt_block.verified_block") as smt:
                with self.assertRaises(ValueError):
                    assemble(args)
                pressure.assert_not_called()
                smt.assert_not_called()

    def test_cross_cell_effective_reuse_before_decode(self):
        args = inputs()
        later = copy.deepcopy(args[1][1])
        later["plan"]["cell"][1] = "other"
        args[1].append(later)
        args[0].append(dict(phase="calibration", cell=later["plan"]["cell"][:]))
        with patch("pressure_replay.bind") as pressure, patch(
            "smt_block.verified_block"
        ) as smt:
            with self.assertRaisesRegex(ValueError, "reused"):
                assemble(args)
            pressure.assert_not_called()
            smt.assert_not_called()

    def test_single_family_wrappers_refuse_other_families(self):
        expected, cells, limits, budget = inputs()
        with patch("pressure_replay.bind") as pressure, patch(
            "smt_block.verified_block"
        ) as smt:
            with self.assertRaises(ValueError):
                smt_matrix.assemble(
                    expected, cells, limits, {"bytes": budget["bytes"], "records": 1000}
                )
            with self.assertRaises(ValueError):
                pressure_matrix.assemble(
                    expected,
                    cells,
                    limits,
                    budget["bytes"],
                    pressure=None,
                    native_blocks=None,
                    native_policy=None,
                )
            pressure.assert_not_called()
            smt.assert_not_called()

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary"
    )
    def test_native_pressure_with_synthetic_smt(self):
        result = assemble(inputs(native=True))
        self.assertEqual(
            [x["cell"][0] for x in result["cells"]], ["saturated-smt", "memory"]
        )
        self.assertEqual(
            result["cells"][1]["slots"][0]["arms"]["fixed"][0]["replay"][
                "policy_contrast"
            ]["arm"],
            "fixed",
        )


if __name__ == "__main__":
    unittest.main()
