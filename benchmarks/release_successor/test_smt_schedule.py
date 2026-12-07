import copy
import unittest

from test_smt_block import fixture, replay
import smt_schedule


class ScheduleTest(unittest.TestCase):
    def test_real_audited_block_and_counts(self):
        rows, controls = fixture()
        result = smt_schedule.bind(replay(rows, controls))
        self.assertEqual(
            result["cores"][0]["counts"]["measurement"], {"ts": 1, "ves": 0}
        )

    def test_schedule_changes_and_seed_does_not_change_schedule(self):
        _, controls = fixture()
        original = smt_schedule.project(controls)
        changed = dict(controls, seed=controls["seed"] + 1)
        self.assertEqual(original, smt_schedule.project(changed))
        for field, value in (
            ("ves_percent", 50),
            ("offered_per_core_per_second", 2),
            ("measurement_ns", 2_000_000_000),
        ):
            self.assertNotEqual(
                original, smt_schedule.project(dict(controls, **{field: value}))
            )
        with self.assertRaises(ValueError):
            smt_schedule.project(dict(controls, workload="pointer-chase"))

    def test_rejects_tampered_rows_and_counts(self):
        rows, controls = fixture()
        block = replay(rows, controls)
        for change in (
            lambda x: x["offers"][0].update(offer=2),
            lambda x: x["offers"][0].update(**{"class": "ves"}),
            lambda x: x["audit"]["cores"][0]["classes"]["ts"][
                "measurement_offers"
            ].update(on_time=0),
        ):
            bad = copy.deepcopy(block)
            change(bad)
            with self.assertRaises(ValueError):
                smt_schedule.bind(bad)
        bad = copy.deepcopy(block)
        bad["offers"].clear()
        with self.assertRaises(ValueError):
            smt_schedule.bind(bad)


if __name__ == "__main__":
    unittest.main()
