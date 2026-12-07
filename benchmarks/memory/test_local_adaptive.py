import unittest

from local_adaptive import measure


def offer(index, outcome, completion_ns):
    scheduled_ns = index * 1_000_000
    return {
        "type": "offer",
        "index": index,
        "scheduler": "ves" if index % 2 else "ts",
        "scheduled_ns": scheduled_ns,
        "attempt_ns": scheduled_ns,
        "completion_ns": completion_ns,
        "outcome": outcome,
    }


def trace():
    return [
        {
            "type": "summary",
            "mode": "adaptive",
            "offers": 4,
            "period_us": 1000,
            "warmup_ms": 1,
            "measurement_ms": 3,
            "timed_out": False,
        },
        offer(0, "value", 100_000),
        offer(1, "value", 1_500_000),
        offer(2, "busy", 2_000_000),
        offer(3, "value", 4_500_000),
    ]


class LocalComparisonTests(unittest.TestCase):
    def test_drain_completion_counts_in_latency_only(self):
        result = measure(trace(), "adaptive", 4, 1, 3)
        self.assertEqual(result["offers"], 3)
        self.assertEqual(result["outcomes"]["value"], 2)
        self.assertEqual(result["outcomes"]["busy"], 1)
        self.assertAlmostEqual(result["completed_per_second"], 1000 / 3)
        self.assertEqual(result["p99_ns"], 1_500_000)

    def test_noncanonical_schedule_is_rejected(self):
        records = trace()
        records[2]["scheduled_ns"] -= 1
        with self.assertRaisesRegex(ValueError, "offer 1"):
            measure(records, "adaptive", 4, 1, 3)
