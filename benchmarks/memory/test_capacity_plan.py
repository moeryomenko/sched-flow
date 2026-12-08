import unittest

from capacity_plan import OBJECT_BYTES, RATIOS, WORKER_COUNTS, demand_fairness, plan


def observation(value):
    return {"value": value, "status": "available"}


def cpu(number, core, siblings):
    return {
        "cpu": number,
        "package_id": observation(0),
        "core_id": observation(core),
        "siblings": observation(siblings),
    }


class CapacityPlanTest(unittest.TestCase):
    def test_staged_axes_and_effective_worker_assignment(self):
        hardware = {
            "cpu_scope": {"effective_cpus": observation([5, 9, 15])},
            "topology": [cpu(5, 0, [5, 9]), cpu(9, 0, [5, 9]), cpu(15, 1, [15])],
        }
        matrix = plan(hardware, 27)
        self.assertEqual(matrix, plan(hardware, 27))
        rows = matrix["cases"]
        self.assertEqual(len(rows), 33)
        for stage, name, values in (
            ("worker-count", "workers", WORKER_COUNTS),
            ("remote-free", "remote_free_percent", RATIOS),
            ("class-mix", "ves_percent", RATIOS),
            ("object-size", "object_bytes", OBJECT_BYTES),
        ):
            self.assertEqual(
                [row[name] for row in rows if row["stage"] == stage], list(values)
            )
        self.assertEqual(rows[1]["worker_cpus"], [5, 15])
        self.assertTrue(rows[2]["oversubscribed"])
        self.assertEqual(
            [row["worker_cpus"] for row in rows if row["stage"] == "placement"],
            [[5, 9], [5, 15]],
        )
        self.assertTrue(all(row["status"] == "NOT_RUN" for row in rows))

    def test_jain_normalizes_demand_and_marks_zero_denominators(self):
        def row(slot, demand, satisfied, *, active=True):
            return {
                "slot": slot,
                "generation": 1,
                "active": active,
                "eligible_bytes": demand,
                "satisfied_bytes": satisfied,
            }

        rows = [
            row(0, 100, 100),
            row(1, 200, 100),
            row(2, 0, 0),
            row(3, 0, 0, active=False),
        ]
        result = demand_fairness(rows)
        self.assertEqual(result["eligible_slots"], 2)
        self.assertEqual(result["inactive_slots"], 1)
        self.assertEqual(result["zero_demand_slots"], 1)
        self.assertAlmostEqual(result["jain"], 0.9)
        self.assertEqual(
            demand_fairness([row(0, 100, 0)])["reason"], "zero-satisfaction"
        )
        self.assertEqual(demand_fairness([])["reason"], "no-eligible-demand")
        with self.assertRaisesRegex(ValueError, "duplicate"):
            demand_fairness(rows + [rows[0]])
