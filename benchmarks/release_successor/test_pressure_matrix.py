import copy
import hashlib
import os
import unittest
from unittest.mock import patch

import pressure_matrix
import memory_input
from test_pressure_arm import data, native_blocks, native_policy, BENCH
import runpy


def inputs(native=False):
    datasets = [data("memory", native=native), data("shutdown", native=native)]
    limits = copy.deepcopy(datasets[1][1])
    limits["duration_ns"] = max(d[1]["duration_ns"] for d in datasets)
    cells = [
        dict(plan=d[0], pins=d[2], captures=d[3], budget=d[4], policy_controls=d[5])
        for d in datasets
    ]
    expected = [dict(phase=c["plan"]["phase"], cell=c["plan"]["cell"]) for c in cells]
    return [expected, cells, limits, 24_000_000]


def assemble(args):
    return pressure_matrix.assemble(
        *args,
        pressure=runpy.run_path(str(BENCH / "pressure-workloads" / "workloads.py")),
        native_blocks=native_blocks,
        native_policy=native_policy,
    )


class MatrixTests(unittest.TestCase):
    def test_preflight_rejects_late_failure_before_decode(self):
        def duplicate_raw(a):
            raw = a[1][0]["captures"][0]["arms"]["fixed"][0]
            a[1][1]["captures"][0]["arms"]["fixed"][0] = raw
            a[1][1]["pins"][0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()

        def duplicate_effective(a):
            a[1][1] = copy.deepcopy(a[1][0])
            a[1][1]["plan"]["cell"][1] = "different-case"
            a[0][1] = dict(phase="calibration", cell=a[1][1]["plan"]["cell"])

        for mutate in (
            lambda a: a[1].reverse(),
            lambda a: a[1].pop(),
            lambda a: a[1][1]["pins"][5]["arms"]["candidate"].__setitem__(0, "0" * 64),
            lambda a: a.__setitem__(3, 1),
            lambda a: a[1][1].update(budget=1),
            duplicate_raw,
            duplicate_effective,
        ):
            args = inputs()
            mutate(args)
            with self.subTest(mutate=mutate), patch("pressure_replay.bind") as replay:
                with self.assertRaises(ValueError):
                    assemble(args)
                replay.assert_not_called()

    def test_cross_phase_effective_reuse_rejected_before_decode(self):
        args = inputs()
        later = copy.deepcopy(args[1][0])
        later["plan"]["phase"] = "held-out"
        slots = later["plan"]["slots"]
        for i in range(6, 18):
            slot = copy.deepcopy(slots[0])
            slot.update(
                id=f"s{i}",
                coordinate=i,
                order="fixed-first" if i % 2 == 0 else "candidate-first",
            )
            slot["blocks"][0]["trace"] = memory_input.make_input(
                load="nominal", cutoff_ns=54000000, no_observers=False, rank=i
            )
            slots.append(slot)
        args[1][1] = later
        args[0][1] = dict(phase="held-out", cell=later["plan"]["cell"])
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            args[2][key] *= 3
        with patch("pressure_replay.bind") as replay:
            with self.assertRaisesRegex(ValueError, "reused effective block"):
                assemble(args)
            replay.assert_not_called()

    def test_synthetic_order_and_repeated_block_multiplicity(self):
        args = inputs()
        for cell in args[1]:
            cell["plan"]["geometry"]["blocks"] = 2
            cell["budget"] *= 2
            for slot, pins, captures in zip(
                cell["plan"]["slots"], cell["pins"], cell["captures"]
            ):
                slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
                for arm in ("fixed", "candidate"):
                    pins["arms"][arm].append(pins["arms"][arm][0])
                    captures["arms"][arm].append(captures["arms"][arm][0])
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            args[2][key] *= 2
        args[3] *= 2
        with patch("pressure_replay.bind", return_value={}) as replay:
            result = assemble(args)
        self.assertEqual(
            [x["cell"][0] for x in result["cells"]], ["memory", "shutdown"]
        )
        self.assertEqual(len(result["cells"][0]["slots"][0]["arms"]["fixed"]), 2)
        self.assertEqual(replay.call_count, 48)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary"
    )
    def test_actual_native_matrix(self):
        result = assemble(inputs(native=True))
        self.assertEqual(
            [cell["cell"][0] for cell in result["cells"]], ["memory", "shutdown"]
        )
        self.assertEqual(len(result["cells"][1]["slots"]), 6)


if __name__ == "__main__":
    unittest.main()
