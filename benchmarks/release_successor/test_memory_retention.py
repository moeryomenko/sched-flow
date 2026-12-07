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
import pressure_replay
import test_pressure_arm


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


class MemoryRetentionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        binary = os.environ.get("SCHED_FLOW_PRESSURE_BINARY")
        if not binary:
            return
        args = test_pressure_arm.data("memory")
        cls.trace, cls.controls = args[0]["slots"][0]["blocks"][0]["trace"], args[5]
        cls.pressure = runpy.run_path(
            str(test_pressure_arm.BENCH / "pressure-workloads" / "workloads.py")
        )
        cls.captures = {}
        for arm in ("fixed", "candidate"):
            command = [binary, str(cls.controls["cpu"])] + (
                ["keep-pages"] if arm == "candidate" else []
            )
            cls.captures[arm] = subprocess.run(
                command,
                input=memory_input.wire(cls.trace).encode(),
                capture_output=True,
                check=True,
                timeout=12,
            ).stdout

    def inspect(self, trace, raw, arm="fixed", **changes):
        wire = memory_input.wire(trace).encode()
        options = dict(
            cutoff_ns=trace["cutoff_ns"],
            arm=arm,
            policy_controls=self.controls,
            pressure=self.pressure,
            native_blocks=test_pressure_arm.native_blocks,
            native_policy=test_pressure_arm.native_policy,
        )
        options.update(changes)
        return memory_retention.inspect(
            trace, wire, digest(wire), raw, digest(raw), **options
        )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_native_both_policies_and_tamper(self):
        for arm in ("fixed", "candidate"):
            raw = self.captures[arm]
            result = self.inspect(self.trace, raw, arm)
            self.assertEqual(result["peak_retained_bytes"], 6 * 512 * 1024)
            capture = json.loads(raw)
            for change in (
                lambda x: x["samples"][0].update(retained_bytes=1),
                lambda x: x["samples"][0].update(retained_bytes=False),
                lambda x: x["samples"][1].update(id=9),
                lambda x: x["samples"][1].update(sample_ns=0),
                lambda x: x["samples"][1].update(retained_bytes=0),
                lambda x: x["samples"][-1].update(retained_bytes=1),
                lambda x: x["input_witness"]["rows"][1].update(argument=7),
            ):
                broken = copy.deepcopy(capture)
                change(broken)
                with self.subTest(arm=arm, change=change), self.assertRaises(
                    ValueError
                ):
                    self.inspect(self.trace, json.dumps(broken).encode(), arm)
            with self.assertRaises(ValueError):
                self.inspect(
                    self.trace, raw, arm, cutoff_ns=self.trace["cutoff_ns"] - 1
                )
            with self.assertRaises(ValueError):
                self.inspect(
                    self.trace, raw, "candidate" if arm == "fixed" else "fixed"
                )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_below_cap_and_cutoff_boundary_are_unavailable(self):
        source = json.loads(self.captures["fixed"])
        for count in (5, 6):
            capture = copy.deepcopy(source)
            capture["events"][count:] = [
                dict(id=i, status="unsubmitted") for i in range(count, 18)
            ]
            capture["samples"] = capture["samples"][: count + 1] + [
                capture["samples"][-1]
            ]
            capture["peak_retained_bytes"] = count * memory_retention.UNIT_BYTES
            capture["peak_charge_bytes"] = count * memory_retention.UNIT_BYTES
            capture["retained_before_cleanup_bytes"] = (
                count * memory_retention.UNIT_BYTES
            )
            capture["capacity_rejections"] = 0
            capture["policy"]["discarded_units"] = 0
            if count == 6:
                capture["events"][5]["finish_ns"] = self.trace["cutoff_ns"]
                capture["samples"][6]["sample_ns"] = self.trace["cutoff_ns"]
                capture["samples"][-1]["sample_ns"] = self.trace["cutoff_ns"] + 1
            result = self.inspect(self.trace, json.dumps(capture).encode())
            self.assertIsNone(result["peak_retained_bytes"])

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_wrong_pins_are_rejected_before_decode(self):
        wire = memory_input.wire(self.trace).encode()
        raw = self.captures["fixed"]
        with patch.object(pressure_replay, "bind") as bind:
            with self.assertRaises(ValueError):
                memory_retention.inspect(
                    self.trace,
                    wire,
                    "0" * 64,
                    raw,
                    digest(raw),
                    cutoff_ns=self.trace["cutoff_ns"],
                    arm="fixed",
                    policy_controls=self.controls,
                    pressure=self.pressure,
                    native_blocks=test_pressure_arm.native_blocks,
                    native_policy=test_pressure_arm.native_policy,
                )
            bind.assert_not_called()
