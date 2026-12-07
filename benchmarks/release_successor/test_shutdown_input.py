import copy
import unittest

import shutdown_input


class ShutdownInputTest(unittest.TestCase):
    def setUp(self):
        self.controls = {
            "load": "nominal",
            "cutoff_ns": 72_000_000,
            "seal_coordinate": 7,
            "timeout_control": False,
        }

    def test_schedule_varies_effective_work_inside_the_same_slots(self):
        zero = shutdown_input.make_input(**self.controls, rank=0)
        first = shutdown_input.make_input(**self.controls, rank=1)
        high = shutdown_input.make_input(
            **self.controls, rank=shutdown_input.RANK_CAPACITY - 1
        )
        for trace in (zero, first, high):
            shutdown_input.validate(trace, **self.controls)
            self.assertEqual(len(trace["offers"]), 24)
            self.assertEqual(trace["offers"][7]["offer_ns"], trace["seal_ns"])
            self.assertEqual(trace["offers"][1]["offer_ns"], 3_000_000)
            for offer in trace["offers"]:
                start = offer["id"] * 3_000_000
                self.assertLessEqual(start, offer["offer_ns"])
                self.assertLess(offer["offer_ns"], start + 750_000)
        self.assertNotEqual(
            shutdown_input.effective(zero), shutdown_input.effective(first)
        )
        self.assertNotEqual(
            shutdown_input.effective(first), shutdown_input.effective(high)
        )
        wire = shutdown_input.wire(first).splitlines()
        self.assertEqual(wire[0], "shutdown-successor-v1 72000000 21000000 0 0 24")
        self.assertEqual(wire[3], "2 6093750 work 0 0 0")

    def test_validation_rejects_relabelled_incomplete_or_wrong_schedule(self):
        trace = shutdown_input.make_input(**self.controls, rank=2)
        for key, value in (
            ("rank", 3),
            ("timeout_control", True),
            ("seal_ns", 1),
            ("offers", trace["offers"][:-1]),
        ):
            with self.subTest(key=key):
                altered = dict(trace, **{key: value})
                with self.assertRaises(ValueError):
                    shutdown_input.validate(altered, **self.controls)
        altered = copy.deepcopy(trace)
        altered["offers"][0]["id"] = False
        with self.assertRaises(ValueError):
            shutdown_input.validate(altered, **self.controls)
        with self.assertRaises(ValueError):
            shutdown_input.wire(altered)
        with self.assertRaises(ValueError):
            shutdown_input.effective(altered)

    def test_geometry_rejects_unsupported_controls_and_insufficient_cutoff(self):
        for key, value in (
            ("load", "unknown"),
            ("cutoff_ns", 69_000_000),
            ("seal_coordinate", 6),
            ("timeout_control", 0),
        ):
            with self.subTest(key=key), self.assertRaises(ValueError):
                shutdown_input.make_input(**dict(self.controls, **{key: value}), rank=0)
        with self.assertRaises(ValueError):
            shutdown_input.make_input(
                **self.controls, rank=shutdown_input.RANK_CAPACITY
            )


if __name__ == "__main__":
    unittest.main()
