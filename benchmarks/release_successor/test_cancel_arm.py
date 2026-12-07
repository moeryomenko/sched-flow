import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

import cancel_arm
from pressure_replay import _expected_witness

BENCH = Path(__file__).resolve().parents[1]
PRESSURE = runpy.run_path(str(BENCH / "pressure-workloads" / "workloads.py"))
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_policy


def digest(data):
    return hashlib.sha256(data).hexdigest()


def fixture(seed, ordinal, *, ambiguous=False):
    trace = PRESSURE["generate"]("cancel", seed, 1_000_001, None, False, False)
    wire = (
        PRESSURE["native_input"](trace)
        .replace("cancel ", "cancel-successor-v1 ", 1)
        .encode()
    )
    alloc = dict(id=0, before_ns=-5, after_ns=-4, before_bytes=0, after_bytes=64)
    release = dict(id=0, before_ns=1, after_ns=2, before_bytes=64, after_bytes=0)
    if ambiguous:
        release.update(before_ns=-1, after_ns=1)
    raw = dict(
        workload="cancel",
        cpu=0,
        runtime_threads=0,
        runtime_backing_bytes=1,
        policy=dict(setting="io-first", io_first_turns=0, retirement_first_turns=0),
        input_witness=_expected_witness(wire.decode()),
        events=[dict(id=i, status="unsubmitted") for i in range(18)],
        stops=[dict(id=i, stop_ns=None, phase=None) for i in range(0, 18, 2)],
        phase_counts=dict(idle=0, queued=0, committed=0),
        retention_witness=dict(
            format="cancel-retention-v1",
            initial_ns=-10,
            initial_retained_bytes=0,
            final_ns=1_000_002,
            final_retained_bytes=0,
            transitions=[alloc, release],
        ),
    )
    capture = json.dumps(raw).encode()
    return (
        dict(ordinal=ordinal, wire_sha256=digest(wire), capture_sha256=digest(capture)),
        dict(ordinal=ordinal, trace=trace, wire=wire, capture=capture),
    )


def aggregate(pins, blocks, **kwargs):
    options = dict(
        cutoff_ns=1_000_001,
        cpu=0,
        policy="cancel",
        budget=1_000_000,
        pressure=PRESSURE,
        native_policy=native_policy,
    )
    options.update(kwargs)
    return cancel_arm.aggregate(pins, blocks, **options)


class CancelArmTests(unittest.TestCase):
    def setUp(self):
        a, b = fixture(2021, 0), fixture(2022, 1)
        self.pins, self.blocks = [a[0], b[0]], [a[1], b[1]]

    def test_exact_and_ambiguous(self):
        result = aggregate(self.pins, self.blocks)
        self.assertNotIn("trace_loss_count", result["blocks"][0])
        self.assertEqual(
            (result["peak_retained_bytes"], result["exact_blocks"]), (64, 2)
        )
        pin, block = fixture(2022, 1, ambiguous=True)
        result = aggregate([self.pins[0], pin], [self.blocks[0], block])
        self.assertEqual(result["exact_blocks"], 1)
        self.assertIsNone(result["peak_retained_bytes"])
        self.assertFalse(result["blocks"][0]["policy_exercised"])

    def test_reject_incomplete_reordered_duplicate_and_unbound(self):
        with self.assertRaises(ValueError):
            aggregate(self.pins, self.blocks[:1])
        with self.assertRaises(ValueError):
            aggregate(self.pins, self.blocks[::-1])
        pins, blocks = copy.deepcopy((self.pins, self.blocks))
        blocks[1] = dict(blocks[0], ordinal=1)
        pins[1] = dict(pins[0], ordinal=1)
        with self.assertRaises(ValueError):
            aggregate(pins, blocks)
        blocks = copy.deepcopy(self.blocks)
        blocks[0]["trace"]["seed"] += 1
        with self.assertRaises(ValueError):
            aggregate(self.pins, blocks)
        blocks = copy.deepcopy(self.blocks)
        blocks[0]["trace"]["extra"] = "x" * 65
        with self.assertRaises(ValueError):
            aggregate(self.pins, blocks)
        for changed in (
            dict(cutoff_ns=2),
            dict(cpu=1),
            dict(policy="retirement-first"),
            dict(budget=1),
        ):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                aggregate(self.pins, self.blocks, **changed)

    def test_reject_malformed_or_contradictory_capture(self):
        for change in ("invalid_json", "phase", "missing_transition", "wrong_policy"):
            pins, blocks = copy.deepcopy((self.pins, self.blocks))
            raw = json.loads(blocks[0]["capture"])
            if change == "phase":
                raw["phase_counts"]["queued"] = 1
            if change == "missing_transition":
                raw["retention_witness"]["transitions"].pop()
            if change == "wrong_policy":
                raw["policy"]["setting"] = "retirement-first"
            data = b"{" if change == "invalid_json" else json.dumps(raw).encode()
            blocks[0]["capture"] = data
            pins[0]["capture_sha256"] = digest(data)
            with self.subTest(change=change), self.assertRaises(ValueError):
                aggregate(pins, blocks)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires native pressure binary"
    )
    def test_native_ordered_blocks(self):
        cpu = min(os.sched_getaffinity(0))
        pins, blocks = [], []
        for ordinal, seed in enumerate((2021, 2022)):
            trace = PRESSURE["generate"](
                "cancel", seed, 180_000_000, None, False, False
            )
            wire = (
                PRESSURE["native_input"](trace)
                .replace("cancel ", "cancel-successor-v1 ", 1)
                .encode()
            )
            capture = subprocess.run(
                [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(cpu)],
                input=wire,
                capture_output=True,
                timeout=12,
                check=True,
            ).stdout
            pins.append(
                dict(
                    ordinal=ordinal,
                    wire_sha256=digest(wire),
                    capture_sha256=digest(capture),
                )
            )
            blocks.append(
                dict(ordinal=ordinal, trace=trace, wire=wire, capture=capture)
            )
        result = aggregate(pins, blocks, cutoff_ns=180_000_000, cpu=cpu)
        self.assertEqual(
            (result["peak_retained_bytes"], result["exact_blocks"]), (64, 2)
        )
        self.assertTrue(all(b["policy_exercised"] for b in result["blocks"]))


if __name__ == "__main__":
    unittest.main()
