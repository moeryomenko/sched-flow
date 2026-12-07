import copy
import unittest

import memory_input


class MemoryInputTests(unittest.TestCase):
    def test_all_permutations_are_distinct(self):
        permutations = {
            memory_input.permutation(i) for i in range(memory_input.PERMUTATIONS)
        }
        self.assertEqual(len(permutations), 40320)
        with self.assertRaises(ValueError):
            memory_input.permutation(40320)
        with self.assertRaises(ValueError):
            memory_input.permutation(True)
        self.assertEqual(list(memory_input.rank_range(40318, 2)), [40318, 40319])
        with self.assertRaises(ValueError):
            memory_input.rank_range(0, memory_input.CAPACITY + 1)

    def test_real_wire_preserves_ramp_and_varies_units(self):
        first = memory_input.make_input("nominal", 54000000, False, 0)
        other = memory_input.make_input("nominal", 54000000, False, 17)
        self.assertNotEqual(
            memory_input.effective(first), memory_input.effective(other)
        )
        self.assertNotEqual(memory_input.wire(first), memory_input.wire(other))
        self.assertEqual(
            [o["kind"] for o in first["offers"]], [o["kind"] for o in other["offers"]]
        )
        self.assertEqual(
            [o["offer_ns"] for o in first["offers"]],
            [o["offer_ns"] for o in other["offers"]],
        )
        self.assertTrue(memory_input.wire(other).startswith("memory-successor-v1 "))

    def test_timing_extends_capacity_and_preserves_low_ranks(self):
        base = memory_input.make_input("nominal", 54000000, False, 0)
        jitter = memory_input.make_input("nominal", 54000000, False, 40320)
        high = memory_input.make_input(
            "nominal", 54000000, False, memory_input.CAPACITY - 1
        )
        self.assertEqual(base["offers"][2]["offer_ns"], 6000000)
        self.assertEqual(jitter["offers"][2]["offer_ns"], 6093750)
        self.assertEqual(jitter["offers"][0:2], base["offers"][0:2])
        self.assertNotEqual(
            memory_input.effective(base), memory_input.effective(jitter)
        )
        self.assertNotEqual(
            memory_input.effective(high), memory_input.effective(jitter)
        )
        with self.assertRaises(ValueError):
            memory_input.make_input("nominal", 17 * 3000000 + 7 * 93750, False, 40320)
        with self.assertRaises(ValueError):
            memory_input.make_input("nominal", 54000000, False, memory_input.CAPACITY)

    def test_rejects_tampered_schedule_and_controls(self):
        original = memory_input.make_input("near-knee", 27000000, False, 17)
        for mutate in (
            lambda t: t["offers"][8].update(unit=t["offers"][7]["unit"]),
            lambda t: t["offers"][2].update(offer_ns=1),
            lambda t: t["offers"][0].update(kind="return"),
            lambda t: t.update(no_observers=1),
            lambda t: t.update(cutoff_ns=27000001),
            lambda t: t.update(seed=99),
        ):
            trace = copy.deepcopy(original)
            mutate(trace)
            with self.assertRaises(ValueError):
                memory_input.wire(trace)

    def test_expected_geometry_and_controls_are_checked(self):
        trace = memory_input.make_input("nominal", 54000000, False, 5)
        memory_input.validate(
            trace, load="nominal", cutoff_ns=54000000, no_observers=False
        )
        for kwargs in (
            dict(load="overload", cutoff_ns=54000000, no_observers=False),
            dict(load="nominal", cutoff_ns=1, no_observers=False),
            dict(load="nominal", cutoff_ns=54000000, no_observers=True),
        ):
            with self.assertRaises(ValueError):
                memory_input.validate(trace, **kwargs)


if __name__ == "__main__":
    unittest.main()
