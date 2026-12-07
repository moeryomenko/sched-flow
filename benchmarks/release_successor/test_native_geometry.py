import unittest

import native_geometry as native


def fixture(phase="held-out"):
    count = 18 if phase == "held-out" else 6
    slots = []
    for i in range(count):
        slots.append(
            {
                "id": f"s{i}",
                "coordinate": i,
                "order": "fixed-first" if i % 2 == 0 else "candidate-first",
                "blocks": [{"offer": i, "seed": i}],
            }
        )
    return {
        "version": 1,
        "phase": phase,
        "cell": ["memory", "memory", "nominal"],
        "geometry": {
            "blocks": 1,
            "offers_per_block": {"normal": 1},
            "warmup_ns": 1,
            "measurement_ns": 2,
            "drain_ns": 1,
            "quiescence_ns": 1,
            "placement": [0],
            "file_bytes": 10,
            "record_bytes": 10,
            "memory_bytes": 10,
            "scratch_bytes": 10,
        },
        "slots": slots,
    }


def project(plan, block):
    return {"offer": block["offer"]}


LIMITS = {
    "blocks": 18,
    "offers": 18,
    "duration_ns": 90,
    "file_bytes": 180,
    "record_bytes": 180,
    "memory_bytes": 20,
    "scratch_bytes": 20,
}


class GeometryTests(unittest.TestCase):
    def test_complete_coordinates_and_orders(self):
        plan = fixture()
        result = native.validate_plan(plan, LIMITS, project)
        self.assertEqual(len(result), 18)
        self.assertEqual([x["coordinate"] for x in plan["slots"][-2:]], [16, 17])
        self.assertEqual(
            len(native.validate_plan(fixture("calibration"), LIMITS, project)), 6
        )

    def test_seed_only_duplicate_rejected(self):
        plan = fixture()
        plan["slots"][17]["blocks"][0]["offer"] = 0
        with self.assertRaisesRegex(ValueError, "reused"):
            native.validate_plan(plan, LIMITS, project)

    def test_invalid_controls_bounds_and_orders(self):
        for mutate in (
            lambda p: p["geometry"].update(measurement_ns=0),
            lambda p: p["geometry"].update(scratch_bytes=21),
            lambda p: p["slots"][17].update(order="fixed-first"),
            lambda p: p["slots"][16].update(coordinate=15),
            lambda p: p["geometry"].update(placement=[0, 0]),
        ):
            plan = fixture()
            mutate(plan)
            with self.assertRaises(ValueError):
                native.validate_plan(plan, LIMITS, project)

    def test_population_floors_are_per_arm_and_per_class(self):
        plan = fixture()
        plan["geometry"]["blocks"] = 100
        plan["geometry"]["offers_per_block"] = {"normal": 100, "small": 1}
        rule = {
            "scope": "class",
            "population": "normal",
            "metric": "p99",
            "minimum_count": 10_000,
        }
        self.assertIsNone(native.validate_population_capacity(plan, [rule]))
        for changes in (
            {"minimum_count": 10_001},
            {"population": "small"},
            {"population": "unknown"},
            {"minimum_count": True},
        ):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                native.validate_population_capacity(plan, [dict(rule, **changes)])

    def test_lifecycle_counts_only_one_observation_per_block(self):
        plan = fixture()
        plan["geometry"]["blocks"] = 100
        plan["geometry"]["offers_per_block"]["normal"] = 1_000_000
        rule = {
            "scope": "lifecycle-v1",
            "population": "@lifecycle",
            "metric": "lifecycle-p99",
            "minimum_count": 10_000,
        }
        with self.assertRaisesRegex(ValueError, "cannot reach"):
            native.validate_population_capacity(plan, [rule])
        plan["geometry"]["blocks"] = 10_000
        self.assertIsNone(native.validate_population_capacity(plan, [rule]))

    def test_cross_phase_effective_reuse(self):
        held = fixture()
        calibration = fixture("calibration")
        with self.assertRaisesRegex(ValueError, "reused"):
            native.validate_matrix([calibration, held], LIMITS, project)
        for slot in calibration["slots"]:
            slot["blocks"][0]["offer"] += 100
        self.assertEqual(
            len(native.validate_matrix([calibration, held], LIMITS, project)), 2
        )


if __name__ == "__main__":
    unittest.main()
