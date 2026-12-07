import copy
from pathlib import Path
import runpy
from types import SimpleNamespace
import unittest
from unittest.mock import Mock

import cpu_projection

BENCH = Path(__file__).resolve().parents[1]
CPU = runpy.run_path(str(BENCH / "cpu-workloads" / "cpu_workloads.py"))


def trace(workload="chase", size=8, seed=1):
    return CPU["generate"](
        SimpleNamespace(
            workload=workload,
            seed=seed,
            count=4,
            window_ns=100,
            spacing_ns=10,
            deadline_ns=10,
            table_elements=size,
            chains=2,
            hops=3,
            mix_seed=None,
        )
    )


def project(value, **overrides):
    args = dict(
        adapter=CPU,
        line_bytes=64,
        max_offers=4,
        max_elements=8,
        max_window_ns=100,
        max_projection_bytes=100000,
    )
    args.update(overrides)
    return cpu_projection.project(value, **args)


class CpuProjectionTests(unittest.TestCase):
    def test_seed_alias_rotations_and_actual_starts(self):
        first = trace(size=2, seed=1)
        second = copy.deepcopy(first)
        second["seed"] = 2
        a = CPU["cycle_table"](2, 1, 64)[0]
        b = CPU["cycle_table"](2, 2, 64)[0]
        for left, right in zip(first["offers"], second["offers"], strict=True):
            right["positions"] = [b.index(a[p]) for p in left["positions"]]
        self.assertEqual(project(first), project(second))
        second["offers"][0]["positions"][0] ^= 1
        self.assertNotEqual(project(first), project(second))

    def test_graph_mix_and_deadline(self):
        for family in ("chase", "mixed"):
            with self.subTest(family=family):
                original = trace(family)
                deadline = copy.deepcopy(original)
                deadline["offers"][0]["deadline_ns"] += 1
                self.assertEqual(project(original), project(deadline))
                changed = copy.deepcopy(original)
                # Choose a different actual graph rather than assuming all seeds differ.
                first = project(original)
                for seed in range(2, 50):
                    changed["seed"] = seed
                    if project(changed)["graph_sha256"] != first["graph_sha256"]:
                        break
                self.assertNotEqual(first, project(changed))
                self.assertNotEqual(first, project(original, line_bytes=128))

    def test_affine_source_and_background_effective_work(self):
        first = trace("affine-chase", size=4097, seed=1)
        second = copy.deepcopy(first)
        second["seed"] = 2
        # A controlled identical cycle models graph-equivalent seeds; unlike a
        # mocked validator it still uses the frozen ledger validator.
        cycle = CPU["cycle_table"](4097, 1, 64)
        adapter = dict(CPU, cycle_table=lambda size, seed, line: cycle)
        options = dict(adapter=adapter, max_elements=4097, max_projection_bytes=200000)
        original = project(first, **options)
        changed = project(second, **options)
        self.assertEqual(original["graph_sha256"], changed["graph_sha256"])
        self.assertNotEqual(original, changed)
        affine = next(
            i for i, row in enumerate(first["offers"]) if row["kind"] == "affine"
        )
        background = next(
            i for i, row in enumerate(first["offers"]) if row["kind"] == "background"
        )
        self.assertEqual(original["offers"][background]["hops"], 1)
        self.assertEqual(len(original["offers"][background]["starts"]), 1)
        bg_unused = copy.deepcopy(first)
        bg_unused["offers"][background]["positions"][1] = (
            bg_unused["offers"][background]["positions"][1] + 1
        ) % 4097
        self.assertEqual(project(bg_unused, **options), original)
        self.assertEqual(original["offers"][affine]["elements"], 4096)
        unused = copy.deepcopy(first)
        unused["offers"][affine]["positions"][1] = (
            unused["offers"][affine]["positions"][1] + 1
        ) % 4097
        self.assertEqual(project(unused, **options), original)
        source = copy.deepcopy(first)
        source["offers"][affine]["positions"][0] ^= 1
        self.assertNotEqual(project(source, **options), original)
        wrapped = copy.deepcopy(first)
        wrapped["seed"] += 1024
        self.assertEqual(project(wrapped, **options), original)

    def test_bounds_before_cycle_generation(self):
        bomb = Mock(side_effect=AssertionError("cycle generated"))
        adapter = dict(CPU, cycle_table=bomb)
        for controls in (
            dict(max_offers=3),
            dict(max_elements=7),
            dict(max_window_ns=99),
            dict(max_projection_bytes=10),
            dict(line_bytes=3),
        ):
            with self.subTest(controls=controls), self.assertRaises(ValueError):
                project(trace(), adapter=adapter, **controls)
        bomb.assert_not_called()


if __name__ == "__main__":
    unittest.main()
