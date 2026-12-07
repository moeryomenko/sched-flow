import copy
import hashlib
import json
import unittest

import smt_switch_closure as closure


class SwitchClosureTest(unittest.TestCase):
    def setUp(self):
        self.tasks = {17: {"pid": 11, "start_ns": 1, "end_ns": 200}}
        self.coverage = [
            dict(
                cpu=2,
                initial_tid=17,
                final_tid=0,
                complete=True,
                unfiltered=True,
                producer_loss=0,
                normalization_loss=0,
            ),
            dict(
                cpu=3,
                initial_tid=0,
                final_tid=17,
                complete=True,
                unfiltered=True,
                producer_loss=0,
                normalization_loss=0,
            ),
        ]
        self.obj = dict(
            format="smt-switch-closure-v1",
            clock="CLOCK_MONOTONIC",
            run_id="run",
            boot_id="boot",
            start_ns=10,
            end_ns=100,
            cpus=[2, 3],
            tasks=[dict(tid=17, **self.tasks[17])],
            coverage=self.coverage,
            events=[
                dict(seq=0, time_ns=30, cpu=2, prev_tid=17, next_tid=0),
                dict(seq=1, time_ns=40, cpu=3, prev_tid=0, next_tid=17),
            ],
        )

    def run_artifact(self, obj, **kwargs):
        raw = json.dumps(obj).encode()
        args = dict(
            run_id="run",
            boot_id="boot",
            tasks=self.tasks,
            cpus=[2, 3],
            start_ns=10,
            end_ns=100,
            max_bytes=10000,
            max_records=10,
        )
        args.update(kwargs)
        return closure.inspect(raw, hashlib.sha256(raw).hexdigest(), **args)

    def test_migration_and_boundary_closure(self):
        result = self.run_artifact(self.obj)
        self.assertEqual(
            result["tasks"], [{"tid": 17, "intervals": [[2, 10, 30], [3, 40, 100]]}]
        )

    def test_empty_residency_identifies_coverage_and_source(self):
        obj = copy.deepcopy(self.obj)
        obj["coverage"][0]["initial_tid"] = 0
        obj["coverage"][1]["final_tid"] = 0
        obj["events"] = []
        result = self.run_artifact(obj)
        self.assertEqual(result["cpus"], [2, 3])
        self.assertEqual(
            result["switch_sha256"],
            hashlib.sha256(json.dumps(obj).encode()).hexdigest(),
        )
        self.assertEqual(result["tasks"], [{"tid": 17, "intervals": []}])

    def test_rejects_loss_and_missing_or_bad_boundary(self):
        for change in (
            lambda o: o["coverage"][0].update(producer_loss=1),
            lambda o: o["coverage"][0].update(normalization_loss=1),
            lambda o: o["coverage"][0].update(unfiltered=False),
            lambda o: o["coverage"][0].update(complete=False),
            lambda o: o["coverage"][1].update(final_tid=0),
        ):
            obj = copy.deepcopy(self.obj)
            change(obj)
            with self.subTest(obj=obj), self.assertRaises(ValueError):
                self.run_artifact(obj)

    def test_rejects_gap_overlap_and_ambiguous_time(self):
        for change in (
            lambda o: o["events"][1].update(seq=2),
            lambda o: o["events"][1].update(time_ns=30),
            lambda o: o["events"][0].update(prev_tid=0),
            lambda o: o["events"].reverse(),
            lambda o: o["coverage"][1].update(initial_tid=17),
        ):
            obj = copy.deepcopy(self.obj)
            change(obj)
            with self.subTest(obj=obj), self.assertRaises(ValueError):
                self.run_artifact(obj)

    def test_rejects_untrusted_identity_and_bounds(self):
        for args in (
            dict(boot_id="other"),
            dict(run_id="other"),
            dict(max_records=1),
            dict(max_bytes=1),
            dict(cpus=[2, 1048576]),
            dict(tasks={17: dict(pid=11, start_ns=10, end_ns=200)}),
        ):
            with self.subTest(args=args), self.assertRaises(ValueError):
                self.run_artifact(self.obj, **args)

    def test_rejects_pin_and_duplicate_keys(self):
        raw = b"{}"
        with self.assertRaises(ValueError):
            closure.inspect(
                raw,
                "0" * 64,
                run_id="run",
                boot_id="boot",
                tasks=self.tasks,
                cpus=[2, 3],
                start_ns=10,
                end_ns=100,
                max_bytes=100,
                max_records=10,
            )
        raw = b'{"a":1,"a":2}'
        with self.assertRaises(ValueError):
            closure.inspect(
                raw,
                hashlib.sha256(raw).hexdigest(),
                run_id="run",
                boot_id="boot",
                tasks=self.tasks,
                cpus=[2, 3],
                start_ns=10,
                end_ns=100,
                max_bytes=100,
                max_records=10,
            )
