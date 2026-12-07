import copy
import hashlib
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import native_geometry
import role_resolution
import smt_arm
import smt_block
import smt_payload
import test_native_role_resolver


class MixedWitnessTest(unittest.TestCase):
    def test_graph_commitment_requires_bounded_single_cycle(self):
        import test_smt_block

        _, controls = test_smt_block.fixture()
        controls.update(workload="mixed", footprint_kib=16, ves_percent=50)
        cycle = list(range(4096))
        graph = dict(
            format="successor-smt-mixed-work-v1", cycles=[dict(primary=0, cycle=cycle)]
        )
        projected = smt_payload.project_mixed(controls, graph)
        self.assertEqual(
            projected["schedule"]["format"], "successor-smt-mixed-schedule-v1"
        )
        for mutate in (
            lambda w: w["cycles"][0]["cycle"].__setitem__(1, 0),
            lambda w: w["cycles"][0]["cycle"].pop(),
            lambda w: w["cycles"][0].update(primary=1),
            lambda w: w.update(format="other"),
        ):
            broken = copy.deepcopy(graph)
            mutate(broken)
            with self.assertRaises(ValueError):
                smt_payload.project_mixed(controls, broken)
        with self.assertRaises(ValueError):
            smt_payload.project_mixed(dict(controls, ves_percent=0), graph)
        with self.assertRaises(ValueError):
            smt_payload.project_mixed(dict(controls, footprint_kib=512), graph)
        plan = dict(
            cell=["saturated-smt", "mixed", "nominal"],
            geometry=dict(
                warmup_ns=controls["warmup_ns"],
                measurement_ns=controls["measurement_ns"],
                placement=[0],
                offers_per_block={"ts": 1},
                memory_bytes=16383,
            ),
        )
        with self.assertRaisesRegex(ValueError, "memory bound"):
            smt_arm._project(plan, dict(controls=controls, mixed=graph))

    @classmethod
    def setUpClass(cls):
        binary = os.environ.get("SCHED_FLOW_SMT_MIXED_BINARY")
        if not binary:
            return
        slots, pins, captures = [], [], []
        cls.launches = []
        for i in range(6):
            identity = dict(
                id=f"s{i}",
                coordinate=i,
                order="fixed-first" if i % 2 == 0 else "candidate-first",
            )
            bodies, hashes = {}, {}
            order = ("fixed", "candidate") if i % 2 == 0 else ("candidate", "fixed")
            for arm in order:
                policy = "fixed1" if arm == "fixed" else "fixed2"
                raw = subprocess.run(
                    [
                        binary,
                        "1",
                        policy,
                        "50",
                        "1",
                        "1",
                        str(25 + i),
                        "mixed",
                        "16",
                        str(42 + i),
                        "2",
                        "0",
                        "successor-mixed-v1",
                    ],
                    capture_output=True,
                    check=True,
                    timeout=15,
                ).stdout
                cls.launches.append((identity["id"], arm))
                bodies[arm], hashes[arm] = [raw], [hashlib.sha256(raw).hexdigest()]
            rows = [json.loads(line) for line in bodies["fixed"][0].splitlines()]
            trial, core = rows[:2]
            controls = dict(
                scope=smt_block.SCOPE,
                cores=[{k: core[k] for k in ("primary", "peer", "auxiliary_cpu")}],
                warmup_ns=trial["start_ns"] - trial["origin_ns"],
                measurement_ns=trial["end_ns"] - trial["start_ns"],
                **{k: trial[k] for k in smt_block.TRIAL_FIELDS},
            )
            witness = dict(
                format="successor-smt-mixed-work-v1",
                cycles=[dict(primary=core["primary"], cycle=core["mixed_cycle"])],
            )
            slots.append(
                dict(identity, blocks=[dict(controls=controls, mixed=witness)])
            )
            pins.append(dict(identity, arms=hashes))
            captures.append(dict(identity, arms=bodies))
        geometry = dict(
            blocks=1,
            offers_per_block={"ts": 1, "ves": 1},
            warmup_ns=1000000000,
            measurement_ns=1000000000,
            drain_ns=1,
            quiescence_ns=1,
            placement=[slots[0]["blocks"][0]["controls"]["cores"][0]["primary"]],
            file_bytes=100000,
            record_bytes=100000,
            memory_bytes=1000000,
            scratch_bytes=1000000,
        )
        plan = dict(
            version=1,
            phase="calibration",
            cell=["saturated-smt", "mixed", "nominal"],
            geometry=geometry,
            slots=slots,
        )
        limits = dict(
            blocks=6,
            offers=12,
            duration_ns=12000000012,
            file_bytes=600000,
            record_bytes=600000,
            memory_bytes=1000000,
            scratch_bytes=1000000,
        )
        cls.sample = [
            plan,
            limits,
            {"fixed": "fixed1", "candidate": "fixed2"},
            pins,
            captures,
            {"bytes": 1200000, "records": 1000},
        ]

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SMT_MIXED_BINARY"),
        "native mixed SMT binary required",
    )
    def test_native_mixed_signed_paired_replay_and_tamper(self):
        plan, limits, contrast, pins, captures, budget = self.sample
        self.assertEqual(
            self.launches,
            [
                (f"s{i}", arm)
                for i in range(6)
                for arm in (
                    ("fixed", "candidate") if i % 2 == 0 else ("candidate", "fixed")
                )
            ],
        )
        result = smt_arm.assemble(plan, limits, contrast, pins, captures, budget)
        for slot in result["slots"]:
            for arm in ("fixed", "candidate"):
                self.assertEqual(
                    slot["arms"][arm]["blocks"][0]["payload"]["format"],
                    "successor-smt-mixed-payload-audit-v1",
                )
        descriptor = plan["slots"][0]["blocks"][0]
        block = smt_block.verified_block(
            captures[0]["arms"]["fixed"][0],
            pins[0]["arms"]["fixed"][0],
            descriptor["controls"],
            ("fixed1",),
        )
        self.assertGreater(
            smt_payload.verify_mixed(block, descriptor["mixed"])["checked"], 0
        )
        boolean_graph = copy.deepcopy(block)
        index = boolean_graph["mixed_cycles"][0].index(1)
        boolean_graph["mixed_cycles"][0][index] = True
        with self.assertRaises(ValueError):
            smt_payload.verify_mixed(boolean_graph, descriptor["mixed"])
        altered_task = copy.deepcopy(block)
        task = next(row for row in altered_task["offers"] if row["type"] == "task")
        task["payload_output"] ^= 1
        with self.assertRaises(ValueError):
            smt_payload.verify_mixed(altered_task, descriptor["mixed"])
        duplicate_captures, duplicate_pins = copy.deepcopy((captures, pins))
        duplicate_captures[0]["arms"]["candidate"] = duplicate_captures[0]["arms"][
            "fixed"
        ][:]
        duplicate_pins[0]["arms"]["candidate"] = duplicate_pins[0]["arms"]["fixed"][:]
        with self.assertRaisesRegex(ValueError, "capture reused"):
            smt_arm.assemble(
                plan, limits, contrast, duplicate_pins, duplicate_captures, budget
            )
        for mutate in (
            lambda b: b["mixed"]["cycles"][0]["cycle"].__setitem__(1, 0),
            lambda b: b.pop("mixed"),
            lambda b: b["mixed"]["cycles"][0]["cycle"].__setitem__(0, 1),
        ):
            bad = copy.deepcopy(descriptor)
            mutate(bad)
            with self.assertRaises(ValueError):
                smt_arm._project(plan, bad)
        bad = copy.deepcopy(descriptor)
        cycle = bad["mixed"]["cycles"][0]["cycle"]
        cycle[1], cycle[2] = cycle[2], cycle[1]
        self.assertNotEqual(
            native_geometry._digest(smt_arm._project(plan, descriptor)),
            native_geometry._digest(smt_arm._project(plan, bad)),
        )
        broken = copy.deepcopy(captures)
        rows = [json.loads(line) for line in broken[0]["arms"]["fixed"][0].splitlines()]
        rows[1]["mixed_cycle"][1], rows[1]["mixed_cycle"][2] = (
            rows[1]["mixed_cycle"][2],
            rows[1]["mixed_cycle"][1],
        )
        raw = b"".join(
            json.dumps(row, separators=(",", ":")).encode() + b"\n" for row in rows
        )
        broken[0]["arms"]["fixed"][0] = raw
        wrong = copy.deepcopy(pins)
        wrong[0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()
        with self.assertRaises(ValueError):
            smt_arm.assemble(plan, limits, contrast, wrong, broken, budget)
        f = test_native_role_resolver.NativeRoleResolverTest(methodName="runTest")
        with patch("test_native_evidence.data", return_value=self.sample), patch(
            "test_native_role_resolver.data", return_value=self.sample
        ):
            f.setUp()
        self.addCleanup(f.doCleanups)
        real_resolver = role_resolution.RoleResolver

        def bigger(*args, **kwargs):
            kwargs.update(max_file_bytes=1000000, max_total_bytes=5000000)
            return real_resolver(*args, **kwargs)

        with patch.object(role_resolution, "RoleResolver", side_effect=bigger):
            resolver = f.resolver()
        snapshots = f.resolve(
            resolver,
            bounds=dict(index_bytes=20000, block_bytes=100000, total_bytes=1000000),
        )
        signed = smt_arm.assemble(
            plan,
            limits,
            contrast,
            snapshots["cells"][0]["pins"],
            snapshots["cells"][0]["captures"],
            budget,
        )
        self.assertEqual(result, signed)
