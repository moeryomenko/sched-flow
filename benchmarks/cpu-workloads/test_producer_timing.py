"""Boundary cases for producer timing attribution."""

import unittest
from pathlib import Path

from producer_timing import (
    analyze,
    attribute_wait,
    clock_interval,
    cpu_clock_crosscheck,
    episode,
    parse_trace,
    spillover,
    integrate_thread,
)


class ProducerTimingTest(unittest.TestCase):
    def test_clock_bracket_and_overflow(self):
        self.assertEqual(clock_interval(100, 200, 110, 250), (150, 160))
        with self.assertRaises(ValueError):
            clock_interval(110, 200, 100, 250)
        with self.assertRaises(ValueError):
            clock_interval(100, 0, 110, 2**63 - 1)

    def test_hybrid_and_blocking_episode(self):
        self.assertEqual(episode(100, 75, 80, 85, 90, 105), (5, -25, 5, 5, 15))
        with self.assertRaises(ValueError):
            episode(100, 100, 120, 110, 135, 140)
        with self.assertRaises(ValueError):
            episode(100, 100, None, 110, 135, 140)

    def test_previous_submission_spillover(self):
        self.assertEqual(spillover(350, 100), 250)
        self.assertEqual(spillover(50, 100), 0)
        with self.assertRaises(ValueError):
            spillover(None, 100)

    def test_userspace_record_keeps_missing_trace_missing(self):
        records = [
            [
                "producer_diag_meta",
                "1",
                "2",
                "boot",
                "3",
                "4",
                "5",
                "6",
                "7",
                "100",
                "1",
                "1",
                "1",
                "50000",
                "0",
                "10",
                "1",
            ],
            ["producer_diag_start", "10", "20", "12"],
            ["producer_diag_finish", "50", "60", "52"],
            [
                "producer_diag_row",
                "0",
                "5",
                "13",
                "14",
                "15",
                "25",
                "17",
                "25",
                "30",
                "31",
                "7",
                "32",
                "33",
                "34",
                "35",
                "1",
            ],
            ["producer_diag_offer", "0", "5", "1"],
        ]
        result = analyze(records)
        self.assertEqual(result["trace_status"], "UNSUPPORTED")
        self.assertIsNone(result["offers"][0]["wakeup_delay_ns"])
        self.assertEqual(result["offers"][0]["api_ns"], 1)
        measured = analyze(
            records
            + [
                ["producer_diag_cpu_sample", "100", "150"],
                ["producer_diag_context_switches", "2", "1", "5", "3"],
                ["producer_diag_schedstat", "10", "20", "2", "110", "220", "7"],
            ]
        )
        self.assertEqual(
            measured["producer_context_switches"],
            {"voluntary": 3, "involuntary": 2, "total": 5},
        )
        self.assertEqual(measured["producer_thread_cpu_ns"], 50)
        self.assertEqual(
            measured["schedstat"],
            {"runtime_ns": 100, "runnable_ns": 200, "timeslices": 5},
        )
        with self.assertRaises(ValueError):
            analyze(records + [records[-1]])
        broken = [row.copy() for row in records]
        broken[2][1:] = ["100", "60", "101"]
        with self.assertRaises(ValueError):
            analyze(broken)

    def test_trace_matches_blocked_wait_and_rejects_gaps_and_reuse(self):
        boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        trace = "\n".join(
            [
                "cmd 10/20 [001] 1.000000000: sched:sched_switch: prev_comm=cmd prev_pid=20 prev_prio=120 prev_state=S ==> next_comm=swapper/1 next_pid=0 next_prio=120",
                "cmd 10/20 [001] 1.000100000: sched:sched_wakeup: comm=cmd pid=20 prio=120 target_cpu=001",
                "cmd 10/20 [001] 1.000110000: sched:sched_switch: prev_comm=swapper/1 prev_pid=0 prev_prio=120 prev_state=R ==> next_comm=cmd next_pid=20 next_prio=120",
                "cmd 10/20 [001] 1.000200000: sched:sched_process_exit: comm=cmd pid=20 prio=120 group_dead=false",
            ]
        )
        events = parse_trace(trace, 10, 20, boot, 1_000_000_000, 1_000_150_000)
        episode = attribute_wait(
            events, 999_000_000, 1_000_000_000, 1_000_120_000, 1_000_130_000
        )
        self.assertEqual(episode["wakeup_delay_ns"], 100_000)
        self.assertEqual(episode["runnable_delay_ns"], 10_000)
        self.assertFalse(episode["migrated"])
        with self.assertRaises(ValueError):
            parse_trace(trace + "\nPERF_RECORD_LOST 3 events", 10, 20, boot)
        with self.assertRaises(ValueError):
            parse_trace(
                trace.replace("1.000200000", "1.000120000"),
                10,
                20,
                boot,
                999_000_000,
                1_000_130_000,
            )
        with self.assertRaises(ValueError):
            parse_trace(trace, 11, 20, boot, 999_000_000, 1_000_150_000)
        with self.assertRaises(ValueError):
            parse_trace(
                "\n".join(trace.splitlines()[1:]),
                10,
                20,
                boot,
                999_000_000,
                1_000_150_000,
            )
        with self.assertRaises(ValueError):
            parse_trace(trace, 10, 20, "wrong-boot")

    def test_preemption_needs_no_wakeup_and_migration_is_reported(self):
        preempted = [
            {
                "time": 10,
                "kind": "switch_out",
                "state": "R+",
                "runnable": True,
                "cpu": 2,
            }
        ]
        result = attribute_wait(preempted, 0, 5, 20, 21)
        self.assertTrue(result["preempted"])
        self.assertIsNone(result["runnable_delay_ns"])
        migrated = [
            {
                "time": 10,
                "kind": "switch_out",
                "state": "S",
                "runnable": False,
                "cpu": 2,
            },
            {"time": 15, "kind": "wakeup", "cpu": 4},
            {"time": 18, "kind": "switch_in", "cpu": 4},
        ]
        self.assertTrue(attribute_wait(migrated, 0, 5, 20, 21)["migrated"])
        self.assertIsNone(attribute_wait(migrated[:1], 0, 5, 20, 21))

    def test_scheduler_state_integration_and_cpu_clock_crosscheck(self):
        events = [
            {"time": 0, "kind": "switch_in", "cpu": 1},
            {
                "time": 10,
                "kind": "switch_out",
                "state": "S",
                "runnable": False,
                "cpu": 1,
            },
            {"time": 20, "kind": "wakeup", "cpu": 1},
            {"time": 25, "kind": "switch_in", "cpu": 1},
            {
                "time": 30,
                "kind": "switch_out",
                "state": "R+",
                "runnable": True,
                "cpu": 1,
            },
            {"time": 35, "kind": "switch_in", "cpu": 2},
            {
                "time": 45,
                "kind": "switch_out",
                "state": "S",
                "runnable": False,
                "cpu": 2,
            },
        ]
        result = integrate_thread(events, 0, 50)
        self.assertEqual(
            (result["running_ns"], result["runnable_ns"], result["blocked_ns"]),
            (25, 10, 15),
        )
        self.assertEqual(result["migrations"], 1)
        self.assertTrue(result["running_includes_irq"])
        with self.assertRaises(ValueError):
            integrate_thread(events[1:], 0, 50)

    def test_thread_cpu_clock_is_reported_as_an_aggregate_check(self):
        self.assertEqual(
            cpu_clock_crosscheck(80, 90),
            {"running_minus_thread_cpu_ns": -10, "consistent": False},
        )
        self.assertEqual(
            cpu_clock_crosscheck(100, 90),
            {"running_minus_thread_cpu_ns": 10, "consistent": True},
        )
