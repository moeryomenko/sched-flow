import copy
import hashlib
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import cancel_pairs
import test_cancel_arm
from pressure_replay import _expected_witness

PRESSURE = test_cancel_arm.PRESSURE
POLICY = test_cancel_arm.native_policy


def digest(data):
    return hashlib.sha256(data).hexdigest()


def fixture():
    slots, ledger_pins, pins, captures = [], [], [], []
    for i in range(6):
        trace = PRESSURE["generate"]("cancel", 2021 + i, 180000000, None, False, False)
        wire = cancel_pairs._wire(trace, PRESSURE)
        ident = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(ident, blocks=[dict(trace=trace)]))
        ledger_pins.append(dict(ident, blocks=[digest(cancel_pairs._render(trace))]))
        arms, hashes = {}, {}
        for arm, setting in (("fixed", "io-first"), ("candidate", "retirement-first")):
            transitions = []
            for frame in range(9):
                t = frame * 10 + 1
                transitions.extend(
                    (
                        dict(
                            id=2 * frame,
                            before_ns=t,
                            after_ns=t + 1,
                            before_bytes=0,
                            after_bytes=64,
                        ),
                        dict(
                            id=2 * frame,
                            before_ns=t + 2,
                            after_ns=t + 3,
                            before_bytes=64,
                            after_bytes=0,
                        ),
                    )
                )
            raw = dict(
                workload="cancel",
                cpu=0,
                runtime_threads=0,
                runtime_backing_bytes=1,
                policy=dict(
                    setting=setting, io_first_turns=0, retirement_first_turns=0
                ),
                input_witness=_expected_witness(wire.decode()),
                events=[dict(id=j, status="unsubmitted") for j in range(18)],
                stops=[dict(id=j, stop_ns=None, phase=None) for j in range(0, 18, 2)],
                phase_counts=dict(idle=0, queued=0, committed=0),
                retention_witness=dict(
                    format="cancel-retention-v1",
                    initial_ns=-10,
                    initial_retained_bytes=0,
                    final_ns=180000001,
                    final_retained_bytes=0,
                    transitions=transitions,
                ),
                tag=[i, arm],
            )
            data = json.dumps(raw).encode()
            arms[arm], hashes[arm] = [data], [digest(data)]
        pins.append(dict(ident, arms=hashes))
        captures.append(dict(ident, arms=arms))
    geometry = dict(
        blocks=1,
        offers_per_block=dict(idle=3, queued=3, committed=3, background=9),
        warmup_ns=1,
        measurement_ns=180000000,
        drain_ns=1,
        quiescence_ns=1,
        placement=[0],
        file_bytes=100000,
        record_bytes=100000,
        memory_bytes=100000,
        scratch_bytes=100000,
    )
    plan = dict(
        version=1,
        phase="calibration",
        cell=["cancel", "cancellation-storm", "nominal"],
        geometry=geometry,
        slots=slots,
    )
    limits = dict(
        blocks=6,
        offers=108,
        duration_ns=2000000000,
        file_bytes=600000,
        record_bytes=600000,
        memory_bytes=100000,
        scratch_bytes=100000,
    )
    return dict(
        plan=plan,
        limits=limits,
        ledger_pins=ledger_pins,
        pins=pins,
        captures=captures,
        budget=1000000,
        controls=dict(cpu=0),
        contrast=dict(cancel_pairs.CONTRAST),
        pressure=PRESSURE,
        native_policy=POLICY,
    )


class CancelPairsTest(unittest.TestCase):
    def test_inconclusive_when_policy_not_exercised(self):
        result = cancel_pairs.assemble(**fixture())
        self.assertEqual(len(result["slots"]), 6)
        self.assertEqual(result["slots"][0]["comparison"], "inconclusive")
        self.assertEqual(result["slots"][0]["arms"]["fixed"]["peak_retained_bytes"], 64)

    def test_missing_or_nonzero_trace_loss_is_inconclusive(self):
        args = fixture()
        for entry, pinned in zip(args["captures"], args["pins"], strict=True):
            for arm in cancel_pairs.ARMS:
                raw = json.loads(entry["arms"][arm][0])
                raw["lost_records"] = 0
                data = json.dumps(raw).encode()
                entry["arms"][arm][0], pinned["arms"][arm][0] = data, digest(data)
        with patch.object(POLICY, "inspect_policy", return_value=({}, {}, True)):
            self.assertEqual(
                cancel_pairs.assemble(**args)["slots"][0]["comparison"], "not-scored"
            )
            raw = json.loads(args["captures"][0]["arms"]["fixed"][0])
            for value in (1, None):
                if value is None:
                    raw.pop("lost_records", None)
                else:
                    raw["lost_records"] = value
                data = json.dumps(raw).encode()
                args["captures"][0]["arms"]["fixed"][0] = data
                args["pins"][0]["arms"]["fixed"][0] = digest(data)
                self.assertEqual(
                    cancel_pairs.assemble(**args)["slots"][0]["comparison"],
                    "inconclusive",
                )

    def test_ambiguous_retention_is_inconclusive(self):
        args = fixture()
        raw = json.loads(args["captures"][0]["arms"]["fixed"][0])
        events = raw["retention_witness"]["transitions"]
        events[0].update(before_ns=-5, after_ns=-4)
        events[1].update(before_ns=-1, after_ns=1)
        for frame in range(1, 9):
            at = 180000000 + 10 * frame
            events[2 * frame].update(before_ns=at, after_ns=at + 1)
            events[2 * frame + 1].update(before_ns=at + 2, after_ns=at + 3)
        raw["retention_witness"]["final_ns"] = 180001000
        data = json.dumps(raw).encode()
        args["captures"][0]["arms"]["fixed"][0] = data
        args["pins"][0]["arms"]["fixed"][0] = digest(data)
        result = cancel_pairs.assemble(**args)["slots"][0]
        self.assertIsNone(result["arms"]["fixed"]["peak_retained_bytes"])
        self.assertEqual(result["comparison"], "inconclusive")

    def test_same_slot_repeat_requires_distinct_evidence(self):
        args = fixture()
        args["plan"]["geometry"]["blocks"] = 2
        args["limits"].update(
            blocks=12,
            offers=216,
            duration_ns=4000000000,
            file_bytes=1200000,
            record_bytes=1200000,
        )
        for index, slot in enumerate(args["plan"]["slots"]):
            slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
            args["ledger_pins"][index]["blocks"].append(
                args["ledger_pins"][index]["blocks"][0]
            )
            for arm in cancel_pairs.ARMS:
                raw = json.loads(args["captures"][index]["arms"][arm][0])
                raw["tag"].append("repeat")
                data = json.dumps(raw).encode()
                args["captures"][index]["arms"][arm].append(data)
                args["pins"][index]["arms"][arm].append(digest(data))
        result = cancel_pairs.assemble(**args)
        self.assertEqual(len(result["slots"][0]["arms"]["fixed"]["blocks"]), 2)
        args["captures"][0]["arms"]["fixed"][1] = args["captures"][0]["arms"]["fixed"][
            0
        ]
        args["pins"][0]["arms"]["fixed"][1] = args["pins"][0]["arms"]["fixed"][0]
        with self.assertRaises(ValueError):
            cancel_pairs.assemble(**args)

    def test_all_preflight_before_capture_parse(self):
        changes = (
            lambda a: a["ledger_pins"].reverse(),
            lambda a: a["pins"].reverse(),
            lambda a: a["plan"]["slots"][1]["blocks"].__setitem__(
                0, copy.deepcopy(a["plan"]["slots"][0]["blocks"][0])
            ),
            lambda a: a["captures"][1]["arms"].update(
                fixed=a["captures"][0]["arms"]["fixed"]
            ),
            lambda a: a["plan"]["geometry"].update(measurement_ns=1),
            lambda a: a["plan"]["slots"][0]["blocks"][0]["trace"].update(
                cutoff_ns=170000000
            ),
            lambda a: a["plan"]["geometry"].update(offers_per_block={"background": 18}),
            lambda a: a["plan"]["geometry"].update(placement=[1]),
            lambda a: a["contrast"].update(candidate="cancel"),
            lambda a: a.update(budget=1),
            lambda a: a["plan"]["geometry"].update(blocks=4097),
        )
        for change in changes:
            args = fixture()
            change(args)
            with self.subTest(change=change), patch(
                "cancel_arm.json.loads", side_effect=AssertionError("decoded")
            ):
                with self.assertRaises(ValueError):
                    cancel_pairs.assemble(**args)

    def test_reendorsed_malformed_capture_rejected(self):
        args = fixture()
        raw = b'{"input_witness":{},"input_witness":{}}'
        args["captures"][0]["arms"]["fixed"][0] = raw
        args["pins"][0]["arms"]["fixed"][0] = digest(raw)
        with self.assertRaises(ValueError):
            cancel_pairs.assemble(**args)

    def test_reendorsed_wrong_policy_rejected(self):
        args = fixture()
        raw = json.loads(args["captures"][0]["arms"]["candidate"][0])
        raw["policy"]["setting"] = "io-first"
        data = json.dumps(raw).encode()
        args["captures"][0]["arms"]["candidate"][0] = data
        args["pins"][0]["arms"]["candidate"][0] = digest(data)
        with self.assertRaises(ValueError):
            cancel_pairs.assemble(**args)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires native pressure binary"
    )
    def test_native_both_arms(self):
        args = fixture()
        cpu = min(os.sched_getaffinity(0))
        args["controls"]["cpu"] = cpu
        args["plan"]["geometry"]["placement"] = [cpu]
        launched = []
        for i, slot in enumerate(args["plan"]["slots"]):
            trace = slot["blocks"][0]["trace"]
            wire = cancel_pairs._wire(trace, PRESSURE)
            order = (
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
            for arm in order:
                mode = cancel_pairs.CONTRAST[arm]
                command = [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(cpu)]
                if mode == "retirement-first":
                    command.append(mode)
                data = subprocess.run(
                    command, input=wire, capture_output=True, timeout=12, check=True
                ).stdout
                launched.append((slot["id"], arm))
                args["captures"][i]["arms"][arm][0] = data
                args["pins"][i]["arms"][arm][0] = digest(data)
        expected = [
            (slot["id"], arm)
            for slot in args["plan"]["slots"]
            for arm in (
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
        ]
        self.assertEqual(launched, expected)
        report = cancel_pairs.assemble(**args)
        self.assertEqual(len(report["slots"]), 6)
        self.assertTrue(
            all(slot["comparison"] == "not-scored" for slot in report["slots"])
        )


if __name__ == "__main__":
    unittest.main()
