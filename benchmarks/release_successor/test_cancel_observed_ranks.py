import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import cancel_observed_ranks
import exact_ranks
import test_cancel_arm

BENCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks

PRESSURE = test_cancel_arm.PRESSURE
POLICY = test_cancel_arm.native_policy


def digest(value):
    return hashlib.sha256(value).hexdigest()


def options(directory, **changes):
    result = dict(
        slot_id="slot-0",
        arm="fixed",
        phase="idle",
        cutoff_ns=180000000,
        cpu=0,
        budget=1000000,
        pressure=PRESSURE,
        native_policy=POLICY,
        native_blocks=native_blocks,
        scratch_dir=directory,
        max_samples=20,
        max_scratch_bytes=160,
        max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
    )
    result.update(changes)
    return result


def native_blocks_for(arm, cpu):
    pins, blocks = [], []
    for ordinal, seed in enumerate((2021, 2022)):
        trace = PRESSURE["generate"]("cancel", seed, 180000000, None, False, False)
        wire = (
            PRESSURE["native_input"](trace)
            .replace("cancel ", "cancel-successor-v1 ", 1)
            .encode()
        )
        command = [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(cpu)]
        if arm == "candidate":
            command.append("retirement-first")
        raw = subprocess.run(
            command, input=wire, capture_output=True, check=True, timeout=12
        ).stdout
        pins.append(
            dict(ordinal=ordinal, wire_sha256=digest(wire), capture_sha256=digest(raw))
        )
        blocks.append(dict(ordinal=ordinal, trace=trace, wire=wire, capture=raw))
    return pins, blocks


def frozen_distribution():
    with patch.object(sys, "path", [str(BENCH / "paired-score"), *sys.path]):
        return runpy.run_path(str(BENCH / "paired-score" / "whole_arms.py"))[
            "Distribution"
        ]()


def expected_samples(blocks, phase, cutoff):
    values = []
    for block in blocks:
        trace, raw = block["trace"], json.loads(block["capture"])
        for offer, row in zip(
            trace["offers"], native_blocks.normalize("cancel", trace, raw), strict=True
        ):
            if (
                offer["offer_ns"] < cutoff
                and row["population"] == phase
                and row.get("payload_return") is not None
                and row["payload_return"] <= cutoff
            ):
                values.append(row["payload_return"] - row["stop"])
    return values


class CancelObservedRanksTest(unittest.TestCase):
    def test_missing_and_wrong_scope_are_not_observed(self):
        pin, block = test_cancel_arm.fixture(2021, 0)
        with tempfile.TemporaryDirectory() as directory:
            args = options(directory, cutoff_ns=1000001)
            result = cancel_observed_ranks.inspect([pin], [block], **args)
            self.assertEqual(result["status"], "inconclusive")
            self.assertIsNone(result["distribution"])
            self.assertEqual(list(Path(directory).iterdir()), [])
            for change in (
                dict(phase="background"),
                dict(arm="other"),
                dict(max_samples=-1),
                dict(max_working_bytes=1),
                dict(scratch_dir=None),
            ):
                with self.subTest(change=change), self.assertRaises(ValueError):
                    cancel_observed_ranks.inspect(
                        [pin], [block], **dict(args, **change)
                    )

    def test_model_inclusive_cutoff_and_no_population_pooling(self):
        trace = PRESSURE["generate"]("cancel", 2021, 180000000, None, False, False)
        pin, block = test_cancel_arm.fixture(2021, 0)
        block["trace"] = trace
        target = trace["offers"][0]["target_phase"]
        rows = []
        for offer in trace["offers"]:
            kind = offer.get("target_phase", "background")
            rows.append(
                dict(
                    population=kind,
                    submit=offer["offer_ns"],
                    arrival=offer["offer_ns"],
                    stop=10,
                    payload_return=(180000000 if offer["id"] == 0 else 180000001),
                )
            )
        audit = dict(
            blocks=[
                dict(
                    trace_loss_count=0,
                    policy_exercised=True,
                    dispositions=dict(unsubmitted=0),
                )
            ],
            peak_retained_bytes=None,
        )
        with tempfile.TemporaryDirectory() as directory:
            with patch.object(
                cancel_observed_ranks.cancel_arm, "aggregate", return_value=audit
            ), patch.object(native_blocks, "normalize", return_value=rows):
                result = cancel_observed_ranks.inspect(
                    [pin], [block], **options(directory, phase=target)
                )
                self.assertEqual(result["distribution"]["n"], 1)
                self.assertEqual(result["distribution"]["max"], 179999990)
                self.assertEqual(result["status"], "insufficient-population")
                other = next(
                    phase for phase in cancel_observed_ranks.PHASES if phase != target
                )
                result = cancel_observed_ranks.inspect(
                    [pin], [block], **options(directory, phase=other)
                )
                self.assertEqual(result["distribution"]["n"], 0)
                rows[0]["arrival"] += 250001
                result = cancel_observed_ranks.inspect(
                    [pin], [block], **options(directory, phase=target)
                )
                self.assertEqual(result["status"], "inconclusive")
                self.assertEqual(result["reasons"], ["producer-lag-p99"])
                self.assertEqual(result["distribution"]["n"], 1)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires native pressure binary"
    )
    def test_native_frozen_parity_bounds_and_snapshot(self):
        cpu = min(os.sched_getaffinity(0))
        with tempfile.TemporaryDirectory() as directory:
            for arm in ("fixed", "candidate"):
                pins, blocks = native_blocks_for(arm, cpu)
                for phase in cancel_observed_ranks.PHASES:
                    args = options(directory, arm=arm, phase=phase, cpu=cpu)
                    result = cancel_observed_ranks.inspect(pins, blocks, **args)
                    self.assertIn(
                        result["status"], ("insufficient-population", "inconclusive")
                    )
                    if result["status"] == "inconclusive":
                        self.assertEqual(result["reasons"], ["producer-lag-p99"])
                    self.assertEqual(result["scope"]["phase"], phase)
                    values = expected_samples(blocks, phase, args["cutoff_ns"])
                    self.assertGreater(len(values), 0)
                    frozen = frozen_distribution()
                    for value in values:
                        frozen.append(value)
                    actual = dict(result["distribution"])
                    actual.pop("scope")
                    self.assertEqual(actual, frozen.report())
                    with self.assertRaises(ValueError):
                        cancel_observed_ranks.inspect(
                            pins, blocks, **dict(args, max_samples=0)
                        )
                broken_pins = copy.deepcopy(pins)
                broken_pins[0]["capture_sha256"] = "0" * 64
                with self.assertRaises(ValueError):
                    cancel_observed_ranks.inspect(
                        broken_pins, blocks, **options(directory, arm=arm, cpu=cpu)
                    )
                broken_blocks, broken_pins = copy.deepcopy((blocks, pins))
                raw = json.loads(broken_blocks[0]["capture"])
                raw["stops"][0]["phase"] = "wrong"
                encoded = json.dumps(raw).encode()
                broken_blocks[0]["capture"] = encoded
                broken_pins[0]["capture_sha256"] = digest(encoded)
                with self.assertRaises(ValueError):
                    cancel_observed_ranks.inspect(
                        broken_pins,
                        broken_blocks,
                        **options(directory, arm=arm, cpu=cpu)
                    )
                broken_blocks, broken_pins = copy.deepcopy((blocks, pins))
                raw = json.loads(broken_blocks[0]["capture"])
                raw["stops"][0].pop("file_closed")
                encoded = json.dumps(raw).encode()
                broken_blocks[0]["capture"] = encoded
                broken_pins[0]["capture_sha256"] = digest(encoded)
                with self.assertRaises(ValueError):
                    cancel_observed_ranks.inspect(
                        broken_pins,
                        broken_blocks,
                        **options(directory, arm=arm, cpu=cpu)
                    )
                # Mutate caller-owned input after the inner audit: extraction
                # must still use the same snapshotted evidence.
                original = cancel_observed_ranks.cancel_arm.aggregate

                def mutate(*inner, **kwargs):
                    result = original(*inner, **kwargs)
                    blocks[0]["trace"]["offers"][0]["target_phase"] = "wrong"
                    blocks[0]["capture"] = b"{}"
                    return result

                with patch.object(
                    cancel_observed_ranks.cancel_arm, "aggregate", side_effect=mutate
                ):
                    result = cancel_observed_ranks.inspect(
                        pins, blocks, **options(directory, arm=arm, cpu=cpu)
                    )
                self.assertIn(
                    result["status"], ("insufficient-population", "inconclusive")
                )
                self.assertIsNotNone(result["distribution"])
                self.assertEqual(list(Path(directory).iterdir()), [])


if __name__ == "__main__":
    unittest.main()
