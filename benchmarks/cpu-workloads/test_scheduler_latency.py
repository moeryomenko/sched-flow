import unittest

from scheduler_latency import Event, decompose


class SchedulerLatencyTests(unittest.TestCase):
    operation = {
        "submit_ns": 10,
        "eligible_ns": 20,
        "dispatch_ns": 25,
        "start_ns": 50,
        "end_ns": 90,
        "finish_ns": 110,
    }
    events = [
        Event(5, "switch_in"),
        Event(30, "switch_out_runnable"),
        Event(35, "migrate"),
        Event(40, "switch_in"),
        Event(60, "switch_out_runnable"),
        Event(70, "switch_in"),
        Event(100, "switch_out_blocked"),
    ]

    def attribute(self, events, **override):
        scope = {"trace_start_ns": 0, "trace_end_ns": 120, "lost_records": 0}
        return decompose(self.operation, events, **(scope | override))

    def test_wakeup_and_preemption_do_not_overlap_runtime_or_execution(self):
        row = self.attribute(self.events)
        self.assertEqual(row["runtime_wait"], 30)
        self.assertEqual(row["os_scheduler_wait"], 20)
        self.assertEqual(row["execution_time"], 30)
        self.assertEqual(row["completion_delivery"], 20)
        self.assertEqual(row["total_latency"], 100)

    def test_runnable_time_before_dispatch_stays_in_runtime_wait(self):
        row = self.attribute(
            [Event(5, "wakeup"), Event(25, "switch_in"), *self.events[1:]]
        )
        self.assertEqual(row["runtime_wait"], 30)
        self.assertEqual(row["os_scheduler_wait"], 20)

    def test_unavailable_missing_or_broken_trace_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "zero trace loss"):
            self.attribute(self.events, lost_records=None)
        with self.assertRaisesRegex(ValueError, "state is unknown"):
            self.attribute(self.events[1:])
        with self.assertRaisesRegex(ValueError, "without runnable"):
            self.attribute(
                [*self.events[:1], Event(30, "switch_out_blocked"), *self.events[3:]]
            )

    def test_blocking_body_has_no_four_stage_attribution(self):
        events = self.events[:4] + [
            Event(60, "switch_out_blocked"),
            Event(65, "wakeup"),
            Event(70, "switch_in"),
        ]
        with self.assertRaisesRegex(ValueError, "blocked inside"):
            self.attribute(events)

    def test_native_markers_require_running_worker(self):
        for marker in ("dispatch_ns", "start_ns", "end_ns"):
            with self.subTest(marker=marker):
                stamp = self.operation[marker]
                events = [
                    Event(5, "switch_in"),
                    Event(stamp - 1, "switch_out_runnable"),
                    Event(stamp, "migrate"),
                    Event(stamp + 1, "switch_in"),
                ]
                with self.assertRaisesRegex(ValueError, "outside running state"):
                    self.attribute(events)

    def test_wakeup_tie_does_not_establish_a_running_worker(self):
        events = [
            Event(5, "switch_out_blocked"),
            Event(25, "wakeup"),
            Event(40, "switch_in"),
        ]
        with self.assertRaisesRegex(ValueError, "outside running state"):
            self.attribute(events)
