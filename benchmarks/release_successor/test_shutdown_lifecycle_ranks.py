import copy
import hashlib
import json
import os
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import exact_ranks
import pressure_arm
import shutdown_input
import shutdown_lifecycle_ranks as lifecycle
import test_pressure_arm


class ShutdownLifecycleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        binary = os.environ.get("SCHED_FLOW_PRESSURE_BINARY")
        if not binary:
            return
        cls.args = test_pressure_arm.data("shutdown")
        cpu = cls.args[5]["cpu"]
        cls.launches = []
        for i, slot in enumerate(cls.args[0]["slots"]):
            order = (
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
            for arm in order:
                command = [binary, str(cpu)] + (
                    ["poll-quiescence"] if arm == "candidate" else []
                )
                raw = subprocess.run(
                    command,
                    input=shutdown_input.wire(slot["blocks"][0]["trace"]).encode(),
                    capture_output=True,
                    check=True,
                    timeout=12,
                ).stdout
                cls.launches.append((slot["id"], arm))
                cls.args[3][i]["arms"][arm][0] = raw
                cls.args[2][i]["arms"][arm][0] = hashlib.sha256(raw).hexdigest()
        cls.pressure = runpy.run_path(
            str(test_pressure_arm.BENCH / "pressure-workloads" / "workloads.py")
        )

    def ledger_pins(self, args):
        return [
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                blocks=[
                    hashlib.sha256(shutdown_input.wire(b["trace"]).encode()).hexdigest()
                    for b in slot["blocks"]
                ],
            )
            for slot in args[0]["slots"]
        ]

    def inspect(self, args, directory, **overrides):
        options = dict(
            slot_id="s0",
            arm="fixed",
            pressure=self.pressure,
            native_blocks=test_pressure_arm.native_blocks,
            native_policy=test_pressure_arm.native_policy,
            scratch_dir=directory,
            max_samples=4096,
            max_scratch_bytes=32768,
            max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
        )
        options.update(overrides)
        return lifecycle.inspect(
            args[0], args[1], self.ledger_pins(args), *args[2:], **options
        )

    def test_bad_ledger_pin_fails_before_capture_audit(self):
        args = test_pressure_arm.data("shutdown")
        pins = self.ledger_pins(args)
        pins[0]["blocks"][0] = "0" * 64
        with tempfile.TemporaryDirectory() as directory, patch.object(
            lifecycle.pressure_replay, "bind"
        ) as bind:
            with self.assertRaisesRegex(ValueError, "ledger pin"):
                lifecycle.inspect(
                    args[0],
                    args[1],
                    pins,
                    *args[2:],
                    slot_id="s0",
                    arm="fixed",
                    pressure=None,
                    native_blocks=test_pressure_arm.native_blocks,
                    native_policy=test_pressure_arm.native_policy,
                    scratch_dir=directory,
                    max_samples=4096,
                    max_scratch_bytes=32768,
                    max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
                )
            bind.assert_not_called()

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_native_both_arms_frozen_timing_and_bounds(self):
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
        with tempfile.TemporaryDirectory() as directory:
            for arm in ("fixed", "candidate"):
                result = self.inspect(self.args, directory, arm=arm)
                raw = json.loads(self.args[3][0]["arms"][arm][0])
                if result["distribution"] is not None:
                    self.assertEqual(result["distribution"]["n"], 1)
                    with patch.object(
                        sys,
                        "path",
                        [str(test_pressure_arm.BENCH / "paired-score"), *sys.path],
                    ):
                        frozen = runpy.run_path(
                            str(
                                test_pressure_arm.BENCH
                                / "paired-score"
                                / "whole_arms.py"
                            )
                        )["Distribution"]()
                    frozen.append(raw["quiescent_ns"] - raw["seal_start_ns"])
                    distribution = dict(result["distribution"])
                    distribution.pop("scope")
                    self.assertEqual(distribution, frozen.report())
                else:
                    self.assertIn(result["status"], ("inconclusive", "hard-failure"))
                with self.assertRaises(ValueError):
                    self.inspect(self.args, directory, arm=arm, max_samples=-1)
            bad = copy.deepcopy(self.args)
            bad[2][0]["arms"]["fixed"][0] = "0" * 64
            with self.assertRaises(ValueError):
                self.inspect(bad, directory)
            bad = copy.deepcopy(self.args)
            bad[3].reverse()
            with self.assertRaises(ValueError):
                self.inspect(bad, directory)
            bad = copy.deepcopy(self.args)
            capture = json.loads(bad[3][0]["arms"]["fixed"][0])
            capture["quiescent_ns"] = capture["seal_start_ns"] - 1
            raw = json.dumps(capture).encode()
            bad[3][0]["arms"]["fixed"][0] = raw
            bad[2][0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()
            with self.assertRaises(ValueError):
                self.inspect(bad, directory)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_missing_or_boolean_loss_is_unavailable(self):
        for value in (False, None):
            args = copy.deepcopy(self.args)
            raw = json.loads(args[3][0]["arms"]["fixed"][0])
            if value is None:
                raw.pop("lost_records")
            else:
                raw["lost_records"] = value
            blob = json.dumps(raw).encode()
            args[3][0]["arms"]["fixed"][0] = blob
            args[2][0]["arms"]["fixed"][0] = hashlib.sha256(blob).hexdigest()
            with tempfile.TemporaryDirectory() as directory:
                result = self.inspect(args, directory)
            self.assertIsNone(result["distribution"])
            self.assertIn("trace loss unavailable or nonzero", result["reasons"])

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_hard_timeout_veto_and_no_partial_distribution(self):
        args = copy.deepcopy(self.args)
        for i, slot in enumerate(args[0]["slots"]):
            slot["blocks"][0]["trace"] = shutdown_input.make_input(
                load="nominal",
                cutoff_ns=72000000,
                seal_coordinate=7,
                timeout_control=True,
                rank=i,
            )
        trace = args[0]["slots"][0]["blocks"][0]["trace"]
        raw = subprocess.run(
            [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(args[5]["cpu"])],
            input=shutdown_input.wire(trace).encode(),
            capture_output=True,
            check=True,
            timeout=12,
        ).stdout
        args[3][0]["arms"]["fixed"][0] = raw
        args[2][0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()
        with tempfile.TemporaryDirectory() as directory:
            result = self.inspect(args, directory)
        self.assertEqual(result["status"], "hard-failure")
        self.assertIsNone(result["distribution"])
        self.assertIn("shutdown timed out before quiescence", result["reasons"])

        mixed = copy.deepcopy(self.args)
        mixed[0]["geometry"]["blocks"] = 2
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            mixed[1][key] *= 2
        mixed[4] *= 2
        for i, slot in enumerate(mixed[0]["slots"]):
            timeout_trace = shutdown_input.make_input(
                load="nominal",
                cutoff_ns=72000000,
                seal_coordinate=7,
                timeout_control=True,
                rank=i,
            )
            slot["blocks"].append(dict(trace=timeout_trace))
            for arm in ("fixed", "candidate"):
                mixed[3][i]["arms"][arm].append(mixed[3][i]["arms"][arm][0])
                mixed[2][i]["arms"][arm].append(mixed[2][i]["arms"][arm][0])
        mixed[3][0]["arms"]["fixed"][1] = raw
        mixed[2][0]["arms"]["fixed"][1] = hashlib.sha256(raw).hexdigest()
        with tempfile.TemporaryDirectory() as directory:
            combined = self.inspect(mixed, directory)
        self.assertEqual(combined["status"], "hard-failure")
        self.assertIsNone(combined["distribution"])

        mixed[3][0]["arms"]["fixed"][1] = mixed[3][0]["arms"]["fixed"][0]
        mixed[2][0]["arms"]["fixed"][1] = mixed[2][0]["arms"]["fixed"][0]
        with tempfile.TemporaryDirectory() as directory, self.assertRaisesRegex(
            ValueError, "reused"
        ):
            self.inspect(mixed, directory)
