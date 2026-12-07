import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest
from unittest.mock import patch

import memory_input
import pressure_arm
import shutdown_input

BENCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks
import native_policy


def data(family="memory", native=False):
    cpu = min(os.sched_getaffinity(0))
    adapter = memory_input if family == "memory" else shutdown_input
    controls = (
        dict(load="nominal", cutoff_ns=54000000, no_observers=False)
        if family == "memory"
        else dict(
            load="nominal", cutoff_ns=72000000, seal_coordinate=7, timeout_control=False
        )
    )
    slots, pins, captures = [], [], []
    for i in range(6):
        trace = adapter.make_input(**controls, rank=i)
        identity = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(identity, blocks=[dict(trace=trace)]))
        blobs, hashes = {}, {}
        for arm in ("fixed", "candidate"):
            if native:
                alternate = "keep-pages" if family == "memory" else "poll-quiescence"
                args = [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(cpu)] + (
                    [alternate] if arm == "candidate" else []
                )
                raw = subprocess.run(
                    args,
                    input=adapter.wire(trace).encode(),
                    capture_output=True,
                    timeout=12,
                    check=True,
                ).stdout
            else:
                raw = json.dumps(
                    dict(
                        events=[dict(status="unsubmitted") for _ in trace["offers"]],
                        marker=[i, arm],
                        pre_seal_accepted=0,
                        pre_seal_rejected=0,
                        post_seal_rejected=0,
                        seal_boundary_offers=0,
                    )
                ).encode()
            blobs[arm], hashes[arm] = [raw], [hashlib.sha256(raw).hexdigest()]
        pins.append(dict(identity, arms=hashes))
        captures.append(dict(identity, arms=blobs))
    counts = {"demand": 10, "return": 8} if family == "memory" else {"work": 24}
    geometry = dict(
        blocks=1,
        offers_per_block=counts,
        warmup_ns=1,
        measurement_ns=controls["cutoff_ns"],
        drain_ns=1,
        quiescence_ns=1,
        placement=[cpu],
        file_bytes=1000000,
        record_bytes=1000000,
        memory_bytes=1000000,
        scratch_bytes=1000000,
    )
    plan = dict(
        version=1,
        phase="calibration",
        cell=[family, "case", "nominal"],
        geometry=geometry,
        slots=slots,
    )
    limits = dict(
        blocks=6,
        offers=6 * sum(counts.values()),
        duration_ns=6 * (controls["cutoff_ns"] + 3),
        file_bytes=6000000,
        record_bytes=6000000,
        memory_bytes=1000000,
        scratch_bytes=1000000,
    )
    policy_controls = dict(
        policy_evidence_version=1,
        cpu=cpu,
        caller_affinity=sorted(os.sched_getaffinity(0)),
    )
    return [plan, limits, pins, captures, 12000000, policy_controls]


def assemble(args):
    return pressure_arm.assemble(
        *args,
        pressure=runpy.run_path(str(BENCH / "pressure-workloads" / "workloads.py")),
        native_blocks=native_blocks,
        native_policy=native_policy,
    )


class PressureArmTests(unittest.TestCase):
    def test_preflight_rejects_reordering_reuse_and_bounds(self):
        for mutate in (
            lambda a: a[3].reverse(),
            lambda a: a.__setitem__(4, 1),
            lambda a: a[0]["geometry"].update(record_bytes=1),
            lambda a: a[0]["slots"][1]["blocks"][0].update(
                trace=copy.deepcopy(a[0]["slots"][0]["blocks"][0]["trace"])
            ),
            lambda a: (
                a[3][0]["arms"].update(candidate=a[3][0]["arms"]["fixed"]),
                a[2][0]["arms"].update(candidate=a[2][0]["arms"]["fixed"]),
            ),
        ):
            args = data()
            mutate(args)
            with self.subTest(mutate=mutate), patch("pressure_replay.bind") as replay:
                with self.assertRaises(ValueError):
                    assemble(args)
                replay.assert_not_called()

    def test_memory_cutoff_cannot_crop_tail(self):
        args = data()
        plan = args[0]
        cutoff = 17 * 3_000_000
        plan["geometry"]["measurement_ns"] = cutoff
        for i, slot in enumerate(plan["slots"]):
            slot["blocks"][0]["trace"] = memory_input.make_input(
                load="nominal", cutoff_ns=cutoff, no_observers=False, rank=i
            )
        with patch("pressure_replay.bind") as replay:
            with self.assertRaisesRegex(ValueError, "cropped pressure schedules"):
                assemble(args)
            replay.assert_not_called()

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary"
    )
    def test_actual_captures_and_opposite_arm(self):
        for family in ("memory", "shutdown"):
            args = data(family, native=True)
            result = assemble(args)
            self.assertEqual(len(result["slots"]), 6)
            for slot in result["slots"]:
                for arm in ("fixed", "candidate"):
                    block = slot["arms"][arm][0]
                    self.assertEqual(block["replay"]["policy_contrast"]["arm"], arm)
                    self.assertEqual(
                        sum(
                            v
                            for v in block["replay"]["populations"].values()
                            if type(v) is int
                        ),
                        18 if family == "memory" else 24,
                    )
            args[2][0]["arms"]["fixed"], args[2][0]["arms"]["candidate"] = (
                args[2][0]["arms"]["candidate"],
                args[2][0]["arms"]["fixed"],
            )
            args[3][0]["arms"]["fixed"], args[3][0]["arms"]["candidate"] = (
                args[3][0]["arms"]["candidate"],
                args[3][0]["arms"]["fixed"],
            )
            with self.assertRaises(ValueError):
                assemble(args)


if __name__ == "__main__":
    unittest.main()
