from pathlib import Path
import unittest

from scheduler_latency import Event
from scheduler_trace import decode, scheduler_record_command


class PerfSchedulerTraceTests(unittest.TestCase):
    def test_extracts_woken_worker_and_switch_state(self):
        records = [
            "1.000000001: sched:sched_wakeup_new: comm=has spaces pid=32 prio=120 target_cpu=003",
            "1.000000002: sched:sched_switch: prev_comm=idle prev_pid=0 prev_prio=120 "
            "prev_state=R ==> next_comm=has spaces next_pid=32 next_prio=120",
            "1.000000003: sched:sched_switch: prev_comm=has spaces prev_pid=32 "
            "prev_prio=120 prev_state=R+ ==> next_comm=idle next_pid=0 next_prio=120",
            "1.000000004: sched:sched_migrate_task: comm=has spaces pid=32 prio=120 orig_cpu=003 dest_cpu=004",
        ]
        self.assertEqual(
            decode(records, [32]),
            {
                32: [
                    Event(1000000001, "wakeup"),
                    Event(1000000002, "switch_in"),
                    Event(1000000003, "switch_out_runnable"),
                    Event(1000000004, "migrate"),
                ],
            },
        )

    def test_rejects_lost_or_malformed_records(self):
        with self.assertRaisesRegex(ValueError, "trace loss"):
            decode(["PERF_RECORD_LOST 182"], [32])
        with self.assertRaisesRegex(ValueError, "payload"):
            decode(["0.000000002: sched:sched_switch: malformed"], [32])

    def test_clock_and_cpu_scope_are_explicit(self):
        with self.assertRaisesRegex(ValueError, "CPU coverage"):
            scheduler_record_command(Path("perf.data"), [], ["true"])
        command = scheduler_record_command(Path("perf.data"), [3, 5], ["true"])
        self.assertEqual(command[2:4], ["--clockid", "CLOCK_MONOTONIC"])
        self.assertEqual(command[command.index("-C") + 1], "3,5")
        self.assertEqual(command[-2:], ["--", "true"])
