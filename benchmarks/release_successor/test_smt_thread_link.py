import copy
import hashlib
import json
import os
import subprocess
import time
import unittest
from pathlib import Path

import smt_block
import smt_thread_link
import smt_payload
import test_smt_block


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def encode(rows):
    return b"".join(
        json.dumps(row, separators=(",", ":")).encode() + b"\n" for row in rows
    )


class ThreadLinkTest(unittest.TestCase):
    def test_model_link_and_exact_pin(self):
        rows, controls = test_smt_block.fixture()
        controls.update(workload="mixed", footprint_kib=16, ves_percent=50)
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
        scalar = dict(controls, workload="scalar-integer")
        expected = smt_payload.payload(scalar, 0, 1)
        rows[2].update(
            payload_input=expected["input"],
            payload_output=expected["output"],
            thread_pid=101,
            thread_tid=102,
            thread_exit_tid=102,
        )
        graph = dict(
            format="successor-smt-mixed-work-v1", cycles=[dict(primary=0, cycle=cycle)]
        )
        raw = encode(rows)
        result = smt_thread_link.inspect(
            raw, digest(raw), controls, graph, ("fixed1",), max_tasks=1
        )
        self.assertEqual(result["tasks"][0]["tid"], 102)
        with self.assertRaises(ValueError):
            smt_thread_link.inspect(
                raw, "0" * 64, controls, graph, ("fixed1",), max_tasks=1
            )

    @classmethod
    def setUpClass(cls):
        binary = os.environ.get("SCHED_FLOW_SMT_THREAD_BINARY")
        if not binary:
            return
        cls.raw, cls.controls, cls.graph, cls.bounds = {}, {}, {}, {}
        for arm in ("fixed1", "fixed2"):
            before = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
            raw = subprocess.run(
                [
                    binary,
                    "1",
                    arm,
                    "50",
                    "0",
                    "1",
                    "2000",
                    "mixed",
                    "16",
                    "42",
                    "100",
                    "0",
                    "successor-mixed-tid-v1",
                ],
                capture_output=True,
                check=True,
                timeout=15,
            ).stdout
            after = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
            rows = [json.loads(line) for line in raw.splitlines()]
            trial, core = rows[:2]
            controls = dict(
                scope=smt_block.SCOPE,
                cores=[{k: core[k] for k in ("primary", "peer", "auxiliary_cpu")}],
                warmup_ns=trial["start_ns"] - trial["origin_ns"],
                measurement_ns=trial["end_ns"] - trial["start_ns"],
                **{k: trial[k] for k in smt_block.TRIAL_FIELDS}
            )
            graph = dict(
                format="successor-smt-mixed-work-v1",
                cycles=[dict(primary=core["primary"], cycle=core["mixed_cycle"])],
            )
            cls.raw[arm], cls.controls[arm], cls.graph[arm], cls.bounds[arm] = (
                raw,
                controls,
                graph,
                (before, after),
            )

    def inspect(self, arm, raw=None, **options):
        data = self.raw[arm] if raw is None else raw
        return smt_thread_link.inspect(
            data,
            digest(data),
            self.controls[arm],
            self.graph[arm],
            (arm,),
            max_tasks=options.get("max_tasks", 1000),
        )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SMT_THREAD_BINARY"),
        "native thread-link binary required",
    )
    def test_native_both_policies_clock_and_thread_identity(self):
        for arm in ("fixed1", "fixed2"):
            result = self.inspect(arm)
            before, after = self.bounds[arm]
            self.assertEqual(result["clock"], "CLOCK_MONOTONIC")
            self.assertEqual(result["namespace"], "producer-relative-unverified")
            self.assertTrue(
                before
                <= result["measurement_start_ns"]
                < result["measurement_end_ns"]
                <= after
            )
            self.assertGreater(len(result["tasks"]), 0)
            for task in result["tasks"]:
                self.assertEqual(task["pid"], result["pid"])
                self.assertGreater(task["tid"], 0)
                self.assertLess(task["start_ns"], task["end_ns"])
                self.assertGreaterEqual(task["start_ns"], before)
                self.assertLessEqual(task["end_ns"], after)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SMT_THREAD_BINARY"),
        "native thread-link binary required",
    )
    def test_pins_missing_tampering_and_bounds(self):
        arm = "fixed1"
        rows = [json.loads(line) for line in self.raw[arm].splitlines()]
        task_index = next(i for i, row in enumerate(rows) if row["type"] == "task")
        changes = (
            lambda r: r[0].pop("thread_link_version"),
            lambda r: r[0].update(thread_clock="steady_clock"),
            lambda r: r[0].update(thread_pid=True),
            lambda r: r[task_index].pop("thread_tid"),
            lambda r: r[task_index].update(thread_tid=0),
            lambda r: r[task_index].update(thread_tid=True),
            lambda r: r[task_index].update(
                thread_exit_tid=r[task_index]["thread_tid"] + 1
            ),
            lambda r: r[task_index].update(thread_pid=r[0]["thread_pid"] + 1),
            lambda r: r[task_index].update(ended_ns=r[task_index]["started_ns"]),
            lambda r: r[1]["mixed_cycle"].__setitem__(1, 0),
        )
        for change in changes:
            broken = copy.deepcopy(rows)
            change(broken)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect(arm, encode(broken))
        with self.assertRaises(ValueError):
            smt_thread_link.inspect(
                self.raw[arm],
                "0" * 64,
                self.controls[arm],
                self.graph[arm],
                (arm,),
                max_tasks=1000,
            )
        with self.assertRaises(ValueError):
            self.inspect(arm, max_tasks=0)
        with self.assertRaises(ValueError):
            self.inspect(arm, max_tasks=1)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SMT_THREAD_BINARY")
        and os.environ.get("SCHED_FLOW_SMT_THREAD_BASELINE"),
        "native candidate and baseline required",
    )
    def test_legacy_and_scalar_wire_schema(self):
        for workload, footprint, option in (
            ("mixed", "16", None),
            ("mixed", "16", "successor-mixed-v1"),
            ("scalar-integer", "0", "successor-v1"),
        ):
            shapes = []
            for exe in (
                os.environ["SCHED_FLOW_SMT_THREAD_BASELINE"],
                os.environ["SCHED_FLOW_SMT_THREAD_BINARY"],
            ):
                command = [
                    exe,
                    "1",
                    "fixed1",
                    "50",
                    "0",
                    "1",
                    "25",
                    workload,
                    footprint,
                    "42",
                    "2",
                    "0",
                ]
                if option:
                    command.append(option)
                rows = [
                    json.loads(line)
                    for line in subprocess.run(
                        command, capture_output=True, check=True, timeout=15
                    ).stdout.splitlines()
                ]
                shapes.append(
                    {
                        row["type"]: set(row)
                        for row in rows
                        if row["type"] in ("trial", "core")
                    }
                )
                self.assertNotIn("thread_link_version", rows[0])
                self.assertTrue(all("thread_tid" not in row for row in rows))
            self.assertEqual(shapes[0], shapes[1])
