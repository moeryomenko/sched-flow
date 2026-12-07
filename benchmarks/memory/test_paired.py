import copy
import unittest
import paired


def fixture(count=15):
    arm = {
        "configuration": {"load": "open-loop"},
        "provenance": {"revision": "a" * 40, "binary_sha256": "b" * 64},
        "offered": 100,
        "completed": 90,
        "rejected": 10,
        "throughput_per_second": 9,
        "p99_ns": 10,
        "p999_ns": 20,
    }
    return {
        "schema_version": 1,
        "pairs": [
            {
                "pair_id": str(i),
                "system": copy.deepcopy(arm),
                "fixed": copy.deepcopy(arm),
            }
            for i in range(count)
        ],
    }


class PairedTest(unittest.TestCase):
    def test_constant_effect_and_counts(self):
        data = fixture()
        for pair in data["pairs"]:
            pair["fixed"]["p99_ns"] = 15
        result = paired.analyze(data, seed=3, resamples=200)
        self.assertTrue(result["minimum_pair_count_met"])
        self.assertEqual(
            result["effects"]["p99_ns"], {"mean_difference": 5, "ci95": [5, 5]}
        )
        self.assertEqual(
            result["outcomes"]["fixed"],
            {"offered": 1500, "completed": 1350, "rejected": 150},
        )
        self.assertEqual(result, paired.analyze(data, seed=3, resamples=200))

    def test_short_series_is_ineligible(self):
        self.assertFalse(
            paired.analyze(fixture(14), resamples=20)["minimum_pair_count_met"]
        )

    def test_rejects_bad_inputs(self):
        for mutate in (
            lambda d: d["pairs"].append(copy.deepcopy(d["pairs"][0])),
            lambda d: d["pairs"][0]["fixed"]["configuration"].update(load="closed"),
            lambda d: d["pairs"][0]["fixed"]["provenance"].update(revision="c" * 40),
            lambda d: d["pairs"][0]["fixed"].update(p99_ns=float("nan")),
            lambda d: d["pairs"][0]["fixed"].update(p99_ns=10**1000),
            lambda d: d["pairs"][0]["fixed"].update(offered=True),
            lambda d: d["pairs"][0]["fixed"].update(completed=91),
            lambda d: d["pairs"][0]["fixed"].update(p999_ns=1),
            lambda d: d["pairs"][0].pop("system"),
        ):
            data = fixture()
            mutate(data)
            with self.subTest(), self.assertRaises(ValueError):
                paired.analyze(data, resamples=20)


if __name__ == "__main__":
    unittest.main()
