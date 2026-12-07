import copy
import hashlib
import unittest
from unittest.mock import patch

import smt_arm
import smt_payload
from test_smt_block import fixture, raw


def data():
    slots, pins, captures = [], [], []
    for i in range(6):
        rows, controls = fixture()
        controls.update(warmup_ns=1, measurement_ns=1_999_999_999, steps=25 + i)
        rows[0].update(
            start_ns=20, end_ns=2_000_000_019, steps=25 + i, scalar_payload_version=1
        )
        rows[1]["missed"] = 1
        rows[2]["measured_units"] = controls["steps"]
        value = smt_payload.payload(controls, 0, 1)
        rows[2].update(payload_input=value["input"], payload_output=value["output"])
        rows.append(
            dict(
                type="offer_drop",
                core=0,
                offer=2,
                **{"class": "ts"},
                scheduled_ns=1_000_000_019,
                decided_ns=2_000_000_019,
                disposition="cutoff",
            )
        )
        identity = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(identity, blocks=[{"controls": controls}]))
        arms, hashes = {}, {}
        for arm, policy in (("fixed", "fixed1"), ("candidate", "fixed2")):
            trial = copy.deepcopy(rows)
            trial[0]["policy"] = policy
            blob = raw(trial)
            arms[arm] = [blob]
            hashes[arm] = [hashlib.sha256(blob).hexdigest()]
        pins.append(dict(identity, arms=hashes))
        captures.append(dict(identity, arms=arms))
    geometry = dict(
        blocks=1,
        offers_per_block={"ts": 1},
        warmup_ns=1,
        measurement_ns=1_999_999_999,
        drain_ns=1,
        quiescence_ns=1,
        placement=[0],
        file_bytes=10000,
        record_bytes=10000,
        memory_bytes=10000,
        scratch_bytes=10000,
    )
    plan = dict(
        version=1,
        phase="calibration",
        cell=["saturated-smt", "scalar", "nominal"],
        geometry=geometry,
        slots=slots,
    )
    limits = dict(
        blocks=6,
        offers=6,
        duration_ns=12_000_000_012,
        file_bytes=60000,
        record_bytes=60000,
        memory_bytes=10000,
        scratch_bytes=10000,
    )
    return (
        plan,
        limits,
        {"fixed": "fixed1", "candidate": "fixed2"},
        pins,
        captures,
        {"bytes": 120000, "records": 100},
    )


class ArmTest(unittest.TestCase):
    def test_paired_audits_and_counts(self):
        result = smt_arm.assemble(*data())
        self.assertEqual(len(result["slots"]), 6)
        arm = result["slots"][0]["arms"]["fixed"]
        self.assertEqual(arm["scheduled_measurement_offers"], {"ts": 1, "ves": 0})
        self.assertEqual(arm["blocks"][0]["payload"]["checked"], 1)
        block = arm["blocks"][0]
        self.assertEqual(block["replay"]["audit"]["status"], "unqualified")
        self.assertNotIn("offers", block["replay"])
        self.assertTrue(block["replay"]["audit"]["cores"])

    def test_same_slot_repeated_blocks_are_kept_separate(self):
        args = list(data())
        plan, limits, _, pins, captures, budget = args
        plan["geometry"]["blocks"] = 2
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            limits[key] *= 2
        budget["bytes"] *= 2
        budget["records"] *= 2
        for slot, pinned, captured in zip(plan["slots"], pins, captures):
            slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
            for arm in ("fixed", "candidate"):
                pinned["arms"][arm].append(pinned["arms"][arm][0])
                captured["arms"][arm].append(captured["arms"][arm][0])
        result = smt_arm.assemble(*args)
        arm = result["slots"][0]["arms"]["fixed"]
        self.assertEqual(len(arm["blocks"]), 2)
        self.assertEqual(arm["scheduled_measurement_offers"]["ts"], 2)

    def test_preflight_rejects_bad_inputs_before_replay(self):
        for mutate in (
            lambda a: a[3][0]["arms"]["fixed"].clear(),
            lambda a: a[4].reverse(),
            lambda a: a[5].update(bytes=1),
            lambda a: a[5].update(records=1),
            lambda a: a[0]["geometry"]["offers_per_block"].update(ts=2),
            lambda a: a[2].update(candidate="fixed1"),
            lambda a: a[0]["slots"][1]["blocks"][0]["controls"].update(
                steps=25, seed=100
            ),
            lambda a: a[3][0]["arms"]["fixed"].__setitem__(0, "0" * 64),
        ):
            args = list(data())
            mutate(args)
            with self.subTest(mutate=mutate), patch(
                "smt_block.verified_block"
            ) as replay:
                with self.assertRaises(ValueError):
                    smt_arm.assemble(*args)
                replay.assert_not_called()

    def test_carriage_returns_rejected_before_replay(self):
        args = list(data())
        blob = args[4][0]["arms"]["fixed"][0].replace(b"\n", b"\r\n")
        args[4][0]["arms"]["fixed"][0] = blob
        args[3][0]["arms"]["fixed"][0] = hashlib.sha256(blob).hexdigest()
        with patch("smt_block.verified_block") as replay:
            with self.assertRaises(ValueError):
                smt_arm.assemble(*args)
            replay.assert_not_called()

    def test_witness_tamper_rejected_even_when_rehashed(self):
        args = list(data())
        blob = args[4][0]["arms"]["fixed"][0].replace(
            b'"payload_output":', b'"payload_output":9'
        )
        args[4][0]["arms"]["fixed"][0] = blob
        args[3][0]["arms"]["fixed"][0] = hashlib.sha256(blob).hexdigest()
        with self.assertRaises(ValueError):
            smt_arm.assemble(*args)


if __name__ == "__main__":
    unittest.main()
