import unittest

from scheduler_join import join


class SchedulerJoinTests(unittest.TestCase):
    trial = {
        "thread_link_version": 1,
        "thread_clock": "CLOCK_MONOTONIC",
        "thread_pid": 31,
    }
    task = {
        "type": "task",
        "valid": True,
        "thread_pid": 31,
        "thread_tid": 32,
        "thread_exit_tid": 32,
        "class": "ts",
        "core": 0,
        "generation": 7,
        "offer": 1,
        "submitted_ns": 10,
        "accepted_ns": 20,
        "dispatched_ns": 25,
        "started_ns": 50,
        "ended_ns": 90,
        "retired_ns": 110,
    }
    events = [
        "0.000000005: sched:sched_switch: prev_comm=idle prev_pid=0 prev_prio=120 "
        "prev_state=R ==> next_comm=worker next_pid=32 next_prio=120",
        "0.000000030: sched:sched_switch: prev_comm=worker prev_pid=32 prev_prio=120 "
        "prev_state=R+ ==> next_comm=idle next_pid=0 next_prio=120",
        "0.000000040: sched:sched_switch: prev_comm=idle prev_pid=0 prev_prio=120 "
        "prev_state=R ==> next_comm=worker next_pid=32 next_prio=120",
    ]

    def run_join(self, tasks, **overrides):
        args = {
            "trace_start_ns": 0,
            "trace_end_ns": 120,
            "lost_records": 0,
            "namespace": "common-pid-and-monotonic",
        }
        return join(self.trial, tasks, self.events, **(args | overrides))

    def test_receipt_join_reconciles_four_nonoverlapping_stages(self):
        evidence = self.run_join([self.task])
        row = evidence["operations"][0]
        self.assertEqual(row["worker_tid"], 32)
        self.assertEqual(row["os_scheduler_wait"], 10)
        self.assertEqual(row["runtime_wait"], 30)
        self.assertEqual(row["execution_time"], 40)
        self.assertEqual(row["completion_delivery"], 20)
        self.assertEqual(evidence["by_class"]["ts"]["samples"], 1)

    def test_namespace_missing_identity_and_duplicate_rejected(self):
        with self.assertRaisesRegex(ValueError, "namespace"):
            self.run_join([self.task], namespace="unknown")
        with self.assertRaisesRegex(ValueError, "worker linkage"):
            self.run_join([self.task | {"thread_exit_tid": 34}])
        with self.assertRaisesRegex(ValueError, "duplicated"):
            self.run_join([self.task, self.task])
