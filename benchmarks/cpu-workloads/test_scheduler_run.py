import unittest

from scheduler_run import settings, throttled, verify_capture


class SchedulerScenarioTests(unittest.TestCase):
    def test_external_priority_case_uses_one_cpu_and_multiple_workers(self):
        config = settings("mixed-priorities", {}, [4, 8])
        self.assertEqual(config["cpus"], [4])
        self.assertGreater(config["workers"], len(config["cpus"]))
        self.assertEqual(config["submitters"] * config["operations"], 32000)

    def test_throttle_counters_distinguish_zero_and_unavailable(self):
        def sample(counters):
            return {"cgroup": {"cpu.stat": {"status": "available", "value": counters}}}

        self.assertIsNone(throttled({}, {}))
        self.assertEqual(
            throttled(sample("nr_throttled 12"), sample("nr_throttled 12")), 0
        )
        self.assertEqual(
            throttled(sample("nr_throttled 12"), sample("nr_throttled 15")), 3
        )
        with self.assertRaisesRegex(ValueError, "throttle counter"):
            throttled(sample("nr_throttled 12"), sample("nr_throttled 11"))

    def test_rejects_mismatched_completed_work(self):
        config = settings("idle", {}, [4])
        row = {
            "schema_version": 1,
            "benchmark": "hosted-scheduler-contention",
            "submitters": 1,
            "workers": 1,
            "idle_us": 500,
            "wall_ns": 10,
            "completed": 200,
            "submitter_metrics": [{"completed": 199}],
        }
        with self.assertRaisesRegex(ValueError, "submitter completion count"):
            verify_capture(row, config)
