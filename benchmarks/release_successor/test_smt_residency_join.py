import copy
import hashlib
import json
import os
import unittest
from unittest.mock import patch

import smt_payload
import smt_residency_join as join
import smt_thread_link
import test_smt_block
import test_smt_thread_link


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


class ResidencyJoinTest(unittest.TestCase):
    def setUp(self):
        rows, self.controls = test_smt_block.fixture()
        self.controls.update(workload="mixed", footprint_kib=16, ves_percent=50)
        rows[0].update(
            workload="mixed",
            footprint_kib=16,
            ves_percent=50,
            mixed_payload_version=1,
            thread_link_version=1,
            thread_clock="CLOCK_MONOTONIC",
            thread_pid=101,
        )
        cycle = list(range(4096))
        rows[1].update(footprint_bytes=16384, mixed_cycle=cycle)
        expected = smt_payload.payload(
            dict(self.controls, workload="scalar-integer"), 0, 1
        )
        rows[2].update(
            payload_input=expected["input"],
            payload_output=expected["output"],
            thread_pid=101,
            thread_tid=102,
            thread_exit_tid=102,
        )
        self.producer = test_smt_thread_link.encode(rows)
        self.graph = dict(
            format="successor-smt-mixed-work-v1", cycles=[dict(primary=0, cycle=cycle)]
        )
        self.scope = dict(
            phase="calibration",
            cell=["saturated-smt", "mixed", "nominal"],
            slot="s0",
            arm="fixed",
            ordinal=0,
        )
        self.tasks = {102: dict(pid=101, start_ns=1, end_ns=1000000100)}
        self.cpus = [0, 8]
        self.switch = dict(
            format="smt-switch-closure-v1",
            clock="CLOCK_MONOTONIC",
            run_id="run",
            boot_id="boot",
            start_ns=19,
            end_ns=1000000019,
            cpus=self.cpus,
            tasks=[dict(tid=102, **self.tasks[102])],
            coverage=[
                dict(
                    cpu=0,
                    initial_tid=0,
                    final_tid=0,
                    complete=True,
                    unfiltered=True,
                    producer_loss=0,
                    normalization_loss=0,
                ),
                dict(
                    cpu=8,
                    initial_tid=102,
                    final_tid=102,
                    complete=True,
                    unfiltered=True,
                    producer_loss=0,
                    normalization_loss=0,
                ),
            ],
            events=[],
        )

    def run_join(self, switch=None, *, producer=None, binding_change=None, **options):
        source = self.producer if producer is None else producer
        switch_raw = encoded(self.switch if switch is None else switch)
        controls = options.pop("controls", self.controls)
        tasks = options.pop("tasks", self.tasks)
        cpus = options.pop("cpus", self.cpus)
        scope = options.pop("scope", self.scope)
        contrast = dict(fixed="fixed1", candidate="fixed2")
        binding = dict(
            format="smt-residency-binding-v1",
            scope=copy.deepcopy(scope),
            producer_sha256=digest(source),
            switch_sha256=digest(switch_raw),
            run_id="run",
            boot_id="boot",
            pid_namespace="pidns",
            time_namespace="timens",
            contrast=contrast,
            namespace_relation="common",
            clock="CLOCK_MONOTONIC",
            start_ns=19,
            end_ns=1000000019,
            cpus=cpus,
            tasks=[dict(tid=tid, **tasks[tid]) for tid in sorted(tasks)],
        )
        if binding_change:
            binding_change(binding)
        raw_binding = encoded(binding)
        args = dict(
            scope=scope,
            run_id="run",
            boot_id="boot",
            pid_namespace="pidns",
            time_namespace="timens",
            contrast=contrast,
            tasks=tasks,
            cpus=cpus,
            max_payloads=1000,
            max_switch_bytes=100000,
            max_switch_records=100,
            max_binding_bytes=65536,
        )
        args.update(options)
        return join.inspect(
            source,
            digest(source),
            controls,
            self.graph,
            ("fixed1",),
            switch_raw,
            digest(switch_raw),
            raw_binding,
            digest(raw_binding),
            **args
        )

    def test_complete_gap_and_half_open_edges(self):
        result = self.run_join()
        self.assertEqual(result["status"], "complete")
        self.assertEqual(result["tasks"][0]["scheduler_current_ns"], 10)
        gap = copy.deepcopy(self.switch)
        gap["events"] = [
            dict(seq=0, time_ns=25, cpu=8, prev_tid=102, next_tid=0),
            dict(seq=1, time_ns=28, cpu=8, prev_tid=0, next_tid=102),
        ]
        result = self.run_join(gap)
        self.assertEqual(result["status"], "incomplete")
        self.assertEqual(result["tasks"][0]["scheduler_current_ns"], 7)
        edge = copy.deepcopy(self.switch)
        edge["coverage"][1].update(initial_tid=0, final_tid=0)
        edge["events"] = [
            dict(seq=0, time_ns=23, cpu=8, prev_tid=0, next_tid=102),
            dict(seq=1, time_ns=33, cpu=8, prev_tid=102, next_tid=0),
        ]
        self.assertEqual(self.run_join(edge)["status"], "complete")

    def test_wrong_cpu_missing_coverage_and_external_binding(self):
        wrong = copy.deepcopy(self.switch)
        wrong["coverage"][0].update(initial_tid=102, final_tid=102)
        wrong["coverage"][1].update(initial_tid=0, final_tid=0)
        with self.assertRaisesRegex(ValueError, "unexpected CPU"):
            self.run_join(wrong)
        incomplete = copy.deepcopy(self.switch)
        incomplete["coverage"][1]["unfiltered"] = False
        with self.assertRaises(ValueError):
            self.run_join(incomplete)
        for change in (
            lambda b: b.update(pid_namespace="other"),
            lambda b: b.update(namespace_relation="mapped"),
            lambda b: b.update(producer_sha256="0" * 64),
            lambda b: b["scope"].update(ordinal=1),
        ):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.run_join(binding_change=change)
        with self.assertRaises(ValueError):
            self.run_join(cpus=[8])
        with self.assertRaises(ValueError):
            self.run_join(tasks={102: dict(pid=101, start_ns=19, end_ns=1000000100)})

    def test_distinct_threads_can_overlap_when_one_is_preempted(self):
        tasks = dict(self.tasks, **{})
        tasks[103] = dict(pid=101, start_ns=1, end_ns=1000000100)
        switches = copy.deepcopy(self.switch)
        switches["tasks"] = [dict(tid=tid, **tasks[tid]) for tid in sorted(tasks)]
        switches["events"] = [
            dict(seq=0, time_ns=26, cpu=8, prev_tid=102, next_tid=103),
            dict(seq=1, time_ns=30, cpu=8, prev_tid=103, next_tid=102),
        ]
        linked = dict(
            measurement_start_ns=19,
            measurement_end_ns=1000000019,
            tasks=[
                dict(
                    core=0,
                    offer=1,
                    generation=1,
                    cpu=8,
                    pid=101,
                    tid=102,
                    start_ns=23,
                    end_ns=33,
                ),
                dict(
                    core=0,
                    offer=2,
                    generation=2,
                    cpu=8,
                    pid=101,
                    tid=103,
                    start_ns=26,
                    end_ns=30,
                ),
            ],
        )
        with patch.object(smt_thread_link, "inspect", return_value=linked):
            result = self.run_join(switches, tasks=tasks)
        self.assertEqual(result["status"], "incomplete")
        self.assertEqual([x["scheduler_current_ns"] for x in result["tasks"]], [6, 4])
        self.assertEqual([x["complete"] for x in result["tasks"]], [False, True])

    def test_no_in_window_payload_is_unavailable(self):
        linked = dict(
            measurement_start_ns=19,
            measurement_end_ns=1000000019,
            tasks=[
                dict(
                    core=0,
                    offer=1,
                    generation=1,
                    cpu=8,
                    pid=101,
                    tid=102,
                    start_ns=2,
                    end_ns=10,
                ),
            ],
        )
        with patch.object(smt_thread_link, "inspect", return_value=linked):
            result = self.run_join()
        self.assertEqual(result["status"], "unavailable")
        self.assertEqual(result["tasks"], [])

    def test_external_controls_mutation_cannot_change_snapshot(self):
        actual = smt_thread_link.inspect

        def mutate(*args, **kwargs):
            self.controls["cores"][0]["peer"] = 9
            return actual(*args, **kwargs)

        with patch.object(smt_thread_link, "inspect", side_effect=mutate):
            result = self.run_join()
        self.assertEqual(result["status"], "complete")

    def test_wrong_pin_rejected(self):
        with patch.object(
            smt_thread_link, "inspect", side_effect=AssertionError("decode")
        ) as read:
            with self.assertRaises(ValueError):
                join.inspect(
                    self.producer,
                    digest(self.producer),
                    self.controls,
                    self.graph,
                    ("fixed1",),
                    encoded(self.switch),
                    digest(encoded(self.switch)),
                    b"{}",
                    "0" * 64,
                    scope=self.scope,
                    run_id="run",
                    boot_id="boot",
                    pid_namespace="pidns",
                    time_namespace="timens",
                    contrast=dict(fixed="fixed1", candidate="fixed2"),
                    tasks=self.tasks,
                    cpus=self.cpus,
                    max_payloads=1000,
                    max_switch_bytes=100000,
                    max_switch_records=100,
                    max_binding_bytes=65536,
                )
            read.assert_not_called()

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SMT_THREAD_BINARY"), "native SMT binary required"
    )
    def test_native_payloads_with_modelled_empty_switch_trace(self):
        test_smt_thread_link.ThreadLinkTest.setUpClass()
        fixture = test_smt_thread_link.ThreadLinkTest
        raw = fixture.raw["fixed1"]
        controls = fixture.controls["fixed1"]
        graph = fixture.graph["fixed1"]
        linked = smt_thread_link.inspect(
            raw, digest(raw), controls, graph, ("fixed1",), max_tasks=1000
        )
        start, end = linked["measurement_start_ns"], linked["measurement_end_ns"]
        task_ids = {task["tid"] for task in linked["tasks"]}
        low = min(start, *(item["start_ns"] for item in linked["tasks"])) - 1
        high = max(end, *(item["end_ns"] for item in linked["tasks"])) + 1
        tasks = {
            tid: dict(pid=linked["pid"], start_ns=low, end_ns=high) for tid in task_ids
        }
        cpus = sorted([p[k] for p in controls["cores"] for k in ("primary", "peer")])
        switch = dict(
            format="smt-switch-closure-v1",
            clock="CLOCK_MONOTONIC",
            run_id="native-model",
            boot_id="model",
            start_ns=start,
            end_ns=end,
            cpus=cpus,
            tasks=[dict(tid=tid, **tasks[tid]) for tid in sorted(tasks)],
            coverage=[
                dict(
                    cpu=cpu,
                    initial_tid=0,
                    final_tid=0,
                    complete=True,
                    unfiltered=True,
                    producer_loss=0,
                    normalization_loss=0,
                )
                for cpu in cpus
            ],
            events=[],
        )
        switch_raw = encoded(switch)
        contrast = dict(fixed="fixed1", candidate="fixed2")
        binding = dict(
            format="smt-residency-binding-v1",
            scope=self.scope,
            producer_sha256=digest(raw),
            switch_sha256=digest(switch_raw),
            run_id="native-model",
            boot_id="model",
            pid_namespace="model-pid",
            time_namespace="model-time",
            contrast=contrast,
            namespace_relation="common",
            clock="CLOCK_MONOTONIC",
            start_ns=start,
            end_ns=end,
            cpus=cpus,
            tasks=[dict(tid=tid, **tasks[tid]) for tid in sorted(tasks)],
        )
        binding_raw = encoded(binding)
        result = join.inspect(
            raw,
            digest(raw),
            controls,
            graph,
            ("fixed1",),
            switch_raw,
            digest(switch_raw),
            binding_raw,
            digest(binding_raw),
            scope=self.scope,
            run_id="native-model",
            boot_id="model",
            pid_namespace="model-pid",
            time_namespace="model-time",
            contrast=contrast,
            tasks=tasks,
            cpus=cpus,
            max_payloads=1000,
            max_switch_bytes=100000,
            max_switch_records=100,
            max_binding_bytes=65536,
        )
        self.assertEqual(result["status"], "incomplete")
        self.assertTrue(
            all(task["scheduler_current_ns"] == 0 for task in result["tasks"])
        )
