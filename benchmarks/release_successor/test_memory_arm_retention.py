import copy
import hashlib
import json
import os
import runpy
import subprocess
import unittest
from unittest.mock import patch

import memory_input
import memory_retention
import pressure_arm
import test_pressure_arm


class MemoryArmRetentionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not os.environ.get("SCHED_FLOW_PRESSURE_BINARY"):
            return
        cls.args = test_pressure_arm.data("memory")
        cls.pressure = runpy.run_path(
            str(test_pressure_arm.BENCH / "pressure-workloads" / "workloads.py")
        )
        cls.launches = []
        for i, slot in enumerate(cls.args[0]["slots"]):
            order = (
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
            for arm in order:
                command = [
                    os.environ["SCHED_FLOW_PRESSURE_BINARY"],
                    str(cls.args[5]["cpu"]),
                ]
                if arm == "candidate":
                    command.append("keep-pages")
                raw = subprocess.run(
                    command,
                    input=memory_input.wire(slot["blocks"][0]["trace"]).encode(),
                    capture_output=True,
                    check=True,
                    timeout=12,
                ).stdout
                cls.launches.append((slot["id"], arm))
                cls.args[3][i]["arms"][arm][0] = raw
                cls.args[2][i]["arms"][arm][0] = hashlib.sha256(raw).hexdigest()

    def pins(self, args):
        return [
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                blocks=[
                    hashlib.sha256(memory_input.wire(b["trace"]).encode()).hexdigest()
                    for b in slot["blocks"]
                ],
            )
            for slot in args[0]["slots"]
        ]

    def assemble(self, args, **extra):
        return pressure_arm.assemble(
            *args,
            pressure=self.pressure,
            native_blocks=test_pressure_arm.native_blocks,
            native_policy=test_pressure_arm.native_policy,
            **extra,
        )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_native_both_arms_alternating_and_default_parity(self):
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
        legacy = self.assemble(self.args)
        result = self.assemble(
            self.args, retention=True, ledger_pins=self.pins(self.args)
        )
        for before, after in zip(legacy["slots"], result["slots"], strict=True):
            retained = after.pop("retention")
            self.assertEqual(before, after)
            for arm in ("fixed", "candidate"):
                self.assertEqual(
                    retained["arms"][arm],
                    dict(
                        exact_blocks=1,
                        blocks=1,
                        peak_retained_bytes=memory_retention.CAP_BYTES,
                    ),
                )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_pins_tamper_and_unproved_scope(self):
        pins = self.pins(self.args)
        for broken in (None, pins[:-1], [dict(pins[0], blocks=["0" * 64]), *pins[1:]]):
            with self.subTest(pins=broken), patch.object(
                pressure_arm.pressure_replay, "bind"
            ) as bind:
                with self.assertRaises(ValueError):
                    self.assemble(self.args, retention=True, ledger_pins=broken)
                bind.assert_not_called()
        bad = copy.deepcopy(self.args)
        capture = json.loads(bad[3][0]["arms"]["fixed"][0])
        capture["samples"][1]["id"] = 17
        raw = json.dumps(capture).encode()
        bad[3][0]["arms"]["fixed"][0] = raw
        bad[2][0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()
        with self.assertRaises(ValueError):
            self.assemble(bad, retention=True, ledger_pins=self.pins(bad))
        bad = copy.deepcopy(self.args)
        capture = json.loads(bad[3][0]["arms"]["fixed"][0])
        count = 5
        capture["events"][count:] = [
            dict(id=i, status="unsubmitted") for i in range(count, 18)
        ]
        capture["samples"] = capture["samples"][: count + 1] + [capture["samples"][-1]]
        capture["peak_retained_bytes"] = capture["peak_charge_bytes"] = (
            count * memory_retention.UNIT_BYTES
        )
        capture["retained_before_cleanup_bytes"] = count * memory_retention.UNIT_BYTES
        capture["capacity_rejections"] = 0
        capture["policy"]["discarded_units"] = 0
        raw = json.dumps(capture).encode()
        bad[3][0]["arms"]["fixed"][0] = raw
        bad[2][0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()
        result = self.assemble(bad, retention=True, ledger_pins=self.pins(bad))
        self.assertIsNone(
            result["slots"][0]["retention"]["arms"]["fixed"]["peak_retained_bytes"]
        )
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["candidate"]["peak_retained_bytes"],
            memory_retention.CAP_BYTES,
        )
        self.assertEqual(
            result["slots"][1]["retention"]["arms"]["fixed"]["peak_retained_bytes"],
            memory_retention.CAP_BYTES,
        )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_each_promised_block_requires_exact_distinct_capture(self):
        args = copy.deepcopy(self.args)
        args[0]["geometry"]["blocks"] = 2
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            args[1][key] *= 2
        args[4] *= 2
        for i, slot in enumerate(args[0]["slots"]):
            slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
            order = (
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
            for arm in order:
                command = [
                    os.environ["SCHED_FLOW_PRESSURE_BINARY"],
                    str(args[5]["cpu"]),
                ]
                if arm == "candidate":
                    command.append("keep-pages")
                raw = subprocess.run(
                    command,
                    input=memory_input.wire(slot["blocks"][1]["trace"]).encode(),
                    capture_output=True,
                    check=True,
                    timeout=12,
                ).stdout
                args[3][i]["arms"][arm].append(raw)
                args[2][i]["arms"][arm].append(hashlib.sha256(raw).hexdigest())
        result = self.assemble(args, retention=True, ledger_pins=self.pins(args))
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["fixed"]["exact_blocks"], 2
        )
        raw = json.loads(args[3][0]["arms"]["fixed"][1])
        count = 5
        raw["events"][count:] = [
            dict(id=i, status="unsubmitted") for i in range(count, 18)
        ]
        raw["samples"] = raw["samples"][: count + 1] + [raw["samples"][-1]]
        raw["peak_retained_bytes"] = raw["peak_charge_bytes"] = (
            count * memory_retention.UNIT_BYTES
        )
        raw["retained_before_cleanup_bytes"] = count * memory_retention.UNIT_BYTES
        raw["capacity_rejections"] = 0
        raw["policy"]["discarded_units"] = 0
        data = json.dumps(raw).encode()
        args[3][0]["arms"]["fixed"][1] = data
        args[2][0]["arms"]["fixed"][1] = hashlib.sha256(data).hexdigest()
        result = self.assemble(args, retention=True, ledger_pins=self.pins(args))
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["fixed"],
            dict(exact_blocks=1, blocks=2, peak_retained_bytes=None),
        )
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["candidate"]["peak_retained_bytes"],
            memory_retention.CAP_BYTES,
        )
        args[3][0]["arms"]["fixed"][1] = args[3][0]["arms"]["fixed"][0]
        args[2][0]["arms"]["fixed"][1] = args[2][0]["arms"]["fixed"][0]
        with self.assertRaisesRegex(ValueError, "capture reused"):
            self.assemble(args, retention=True, ledger_pins=self.pins(args))

    def test_memory_only_and_opt_in_contract(self):
        args = test_pressure_arm.data("shutdown")
        with self.assertRaises(ValueError):
            pressure_arm.assemble(
                *args,
                pressure=None,
                native_blocks=None,
                native_policy=None,
                retention=True,
                ledger_pins=[],
            )
        with self.assertRaises(ValueError):
            pressure_arm.assemble(
                *args,
                pressure=None,
                native_blocks=None,
                native_policy=None,
                retention=1,
            )
