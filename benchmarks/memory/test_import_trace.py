import copy
import unittest
import import_trace
import paired


def trace():
    summary = {
        "type": "summary",
        "mode": "system",
        "workers": 2,
        "offers": 4,
        "period_us": 1,
        "drain_timeout_ms": 10,
        "timed_out": False,
    }
    offers = [
        {
            "type": "offer",
            "index": i,
            "scheduler": "ts" if i % 2 == 0 else "ves",
            "scheduled_ns": i * 1000,
            "attempt_ns": i * 1000 + 1,
            "completion_ns": i * 1000 + 100,
            "outcome": "value",
        }
        for i in range(4)
    ]
    offers[2]["outcome"] = "busy"
    offers[3]["completion_ns"] = 5000
    return [summary] + offers


class ImportTest(unittest.TestCase):
    def test_import_counts_late_and_rejections(self):
        result = import_trace.convert(
            trace(), {"host": "synthetic"}, "a" * 40, "b" * 64
        )
        self.assertEqual(result["mode"], "system")
        self.assertEqual(result["arm"]["completed"], 3)
        self.assertEqual(result["arm"]["rejected"], 1)
        self.assertEqual(result["arm"]["throughput_per_second"], 500000)
        self.assertEqual(result["arm"]["p999_ns"], 2000)
        self.assertEqual(result["diagnostics"]["late_completed"], 1)
        self.assertEqual(result["diagnostics"]["rejections"]["busy"], 1)

    def test_imported_arms_feed_analysis_and_zero_on_time(self):
        data = trace()
        for offer in data[1:]:
            offer["completion_ns"] = 5000
        first = import_trace.convert(data, {"host": "synthetic"}, "a" * 40, "b" * 64)
        data[0]["mode"] = "fixed"
        second = import_trace.convert(data, {"host": "synthetic"}, "a" * 40, "b" * 64)
        self.assertEqual(first["arm"]["throughput_per_second"], 0)
        result = paired.analyze(
            {
                "schema_version": 1,
                "pairs": [
                    {"pair_id": "one", "system": first["arm"], "fixed": second["arm"]}
                ],
            },
            resamples=20,
        )
        self.assertFalse(result["minimum_pair_count_met"])
        self.assertEqual(
            result["effects"]["throughput_per_second"]["mean_difference"], 0
        )

    def test_timed_window_excludes_warmup_and_late_throughput(self):
        data = trace()
        data[0].update(offers=4, period_us=1000, warmup_ms=1, measurement_ms=3)
        for i, offer in enumerate(data[1:]):
            offer.update(
                scheduled_ns=i * 1_000_000,
                attempt_ns=i * 1_000_000 + 1,
                completion_ns=i * 1_000_000 + 100,
                outcome="value",
            )
        data[1]["completion_ns"] = 1_500_000  # warmup completion in measurement
        data[4]["completion_ns"] = 4_000_000  # measured completion at cutoff
        result = import_trace.convert(data, {"host": "synthetic"}, "a" * 40, "b" * 64)
        self.assertEqual(result["arm"]["offered"], 3)
        self.assertEqual(result["arm"]["completed"], 3)
        self.assertEqual(result["diagnostics"]["warmup_offered"], 1)
        self.assertEqual(result["diagnostics"]["late_completed"], 1)
        self.assertAlmostEqual(result["arm"]["throughput_per_second"], 2 / 0.003)
        self.assertEqual(result["arm"]["p999_ns"], 1_000_000)
        for changes in (
            {"measurement_ms": 4},
            {"measurement_ms": 0},
            {"warmup_ms": 2**64},
            {"offers": 3},
        ):
            broken = copy.deepcopy(data)
            broken[0].update(changes)
            with self.assertRaises(ValueError):
                import_trace.convert(broken, {"host": "synthetic"}, "a" * 40, "b" * 64)

    def test_rejects_bad_traces(self):
        mutations = [
            lambda d: d[0].update(timed_out=True),
            lambda d: d[1].update(outcome="error"),
            lambda d: d[1].update(outcome="pending"),
            lambda d: d[2].update(index=0),
            lambda d: d[1].update(attempt_ns=-1),
            lambda d: d[1].update(completion_ns=0),
            lambda d: d.pop(),
            lambda d: d[1].update(scheduler="ves"),
        ]
        for mutate in mutations:
            data = copy.deepcopy(trace())
            mutate(data)
            with self.subTest(), self.assertRaises(ValueError):
                import_trace.convert(data, {"host": "synthetic"}, "a" * 40, "b" * 64)


if __name__ == "__main__":
    unittest.main()
