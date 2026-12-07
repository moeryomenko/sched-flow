import copy
import hashlib
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import file_arm
import test_file_input_witness


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


def fixture(phase="calibration"):
    sample = test_file_input_witness.FileInputWitnessTest()
    sample.setUp()
    count = 6 if phase == "calibration" else 18
    slots, ledger_pins, pins, captures = [], [], [], []
    for i in range(count):
        trace = copy.deepcopy(sample.trace)
        trace["seed"] += i
        identity = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(identity, blocks=[dict(trace=trace)]))
        ledger_pins.append(dict(identity, blocks=[digest(file_arm._render(trace))]))
        hashes, bodies = {}, {}
        for arm in ("fixed", "candidate"):
            raw = copy.deepcopy(sample.capture)
            raw["input_witness"]["seed"] = trace["seed"]
            if arm == "candidate":
                raw.update(
                    arm="wait-for-offer",
                    policy=dict(setting="wait-for-offer", acquires=1, yields=0),
                )
            data = encoded(raw)
            hashes[arm], bodies[arm] = [digest(data)], [data]
        pins.append(dict(identity, arms=hashes))
        captures.append(dict(identity, arms=bodies))
    geometry = dict(
        blocks=1,
        offers_per_block={"file": 1},
        warmup_ns=1,
        measurement_ns=100,
        drain_ns=1,
        quiescence_ns=1,
        placement=[4],
        file_bytes=100000,
        record_bytes=100000,
        memory_bytes=16384,
        scratch_bytes=8192,
    )
    plan = dict(
        version=1,
        phase=phase,
        cell=["file", "file-pipeline", "nominal"],
        geometry=geometry,
        slots=slots,
    )
    limits = dict(
        blocks=count,
        offers=count,
        duration_ns=1200000012,
        file_bytes=100000 * count,
        record_bytes=100000 * count,
        memory_bytes=16384,
        scratch_bytes=8192,
    )
    return dict(
        plan=plan,
        limits=limits,
        ledger_pins=ledger_pins,
        pins=pins,
        captures=captures,
        budget=1000000,
        controls=dict(cpu=4),
        contrast=dict(file_arm.CONTRAST),
        adapter=test_file_input_witness.ADAPTER,
        native_blocks=test_file_input_witness.native_blocks,
    )


class FileArmTest(unittest.TestCase):
    def test_exact_source_words_and_native_deadline(self):
        args = fixture()
        plan = args["plan"]
        block = plan["slots"][0]["blocks"][0]
        value = file_arm._project(plan, block, args["adapter"])
        self.assertEqual(value["offers"][0]["first_source_word"], 29)
        self.assertEqual(value["source_recipe"], "file-affine-f32-v1")
        changed = copy.deepcopy(block)
        changed["trace"]["offers"][0]["deadline_ns"] += 1
        self.assertNotEqual(value, file_arm._project(plan, changed, args["adapter"]))
        changed = copy.deepcopy(block)
        changed["trace"]["seed"] += 1 << 24
        self.assertEqual(value, file_arm._project(plan, changed, args["adapter"]))

    def test_projection_supports_more_than_4096_offers(self):
        import native_geometry

        args = fixture()
        plan = args["plan"]
        plan["geometry"].update(
            blocks=11, offers_per_block={"file": 64}, scratch_bytes=524288
        )
        for i, slot in enumerate(plan["slots"]):
            trace = args["adapter"]["generate"](
                "file",
                seed=29 + i,
                count=64,
                spacing_ns=0,
                window_ns=100,
                deadline_ns=70,
            )
            slot["blocks"] = [dict(trace=copy.deepcopy(trace)) for _ in range(11)]
        args["limits"].update(
            blocks=66,
            offers=4224,
            file_bytes=6600000,
            record_bytes=6600000,
            scratch_bytes=524288,
        )
        result = native_geometry.validate_plan(
            plan,
            args["limits"],
            lambda plan, block: file_arm._project(plan, block, args["adapter"]),
        )
        self.assertEqual(len(result) * len(result[0]) * 64, 4224)

    def test_unexercised_policies_fail_closed_and_heldout_slots(self):
        result = file_arm.assemble(**fixture("held-out"))
        self.assertEqual(len(result["slots"]), 18)
        self.assertEqual(
            [x["order"] for x in result["slots"][-2:]],
            ["fixed-first", "candidate-first"],
        )
        self.assertTrue(all(x["comparison"] == "unavailable" for x in result["slots"]))

    def test_coherently_repinned_seed_alias_and_metadata_fail_before_decode(self):
        for change in ("alias", "ledger", "capture", "control", "budget", "scratch"):
            args = fixture()
            if change == "alias":
                trace = copy.deepcopy(args["plan"]["slots"][0]["blocks"][0]["trace"])
                trace["seed"] += 1 << 24
                args["plan"]["slots"][1]["blocks"][0]["trace"] = trace
                args["ledger_pins"][1]["blocks"][0] = digest(file_arm._render(trace))
                for arm in ("fixed", "candidate"):
                    raw = json.loads(args["captures"][1]["arms"][arm][0])
                    raw["input_witness"]["seed"] = trace["seed"]
                    raw = encoded(raw)
                    args["captures"][1]["arms"][arm][0] = raw
                    args["pins"][1]["arms"][arm][0] = digest(raw)
            elif change == "ledger":
                args["ledger_pins"].reverse()
            elif change == "capture":
                args["captures"][1]["arms"]["fixed"] = args["captures"][0]["arms"][
                    "fixed"
                ]
            elif change == "control":
                args["contrast"]["candidate"] = "fixed"
            elif change == "budget":
                args["budget"] = 1
            else:
                args["plan"]["geometry"]["scratch_bytes"] = 8191
            with self.subTest(change=change), patch.object(
                args["native_blocks"], "read_json"
            ) as read:
                with self.assertRaises(ValueError):
                    file_arm.assemble(**args)
                read.assert_not_called()

    def test_reendorsed_wrong_witness_or_policy_rejected(self):
        for change in (
            lambda r: r["input_witness"].update(seed=999),
            lambda r: r["policy"].update(setting="yield-poll"),
        ):
            args = fixture()
            raw = json.loads(args["captures"][0]["arms"]["candidate"][0])
            change(raw)
            blob = encoded(raw)
            args["captures"][0]["arms"]["candidate"][0] = blob
            args["pins"][0]["arms"]["candidate"][0] = digest(blob)
            with self.subTest(change=change), self.assertRaises(ValueError):
                file_arm.assemble(**args)

    def test_incomplete_sink_accounting_fails_closed(self):
        args = fixture()
        report = dict(status="captured", effective=dict(mailbox="yield-poll"))
        raw = json.loads(args["captures"][0]["arms"]["fixed"][0])
        raw["file_stages"][0]["readback_verified"] = False
        blob = encoded(raw)
        args["captures"][0]["arms"]["fixed"][0] = blob
        args["pins"][0]["arms"]["fixed"][0] = digest(blob)

        def audit(*args, arm, **kwargs):
            result = copy.deepcopy(report)
            result["effective"]["mailbox"] = (
                "yield-poll" if arm == "fixed" else "wait-for-offer"
            )
            return result

        with patch.object(file_arm.file_input_witness, "inspect", side_effect=audit):
            result = file_arm.assemble(**args)
        self.assertFalse(
            result["slots"][0]["arms"]["fixed"][0]["sink_readback_complete"]
        )
        self.assertEqual(result["slots"][0]["comparison"], "unavailable")

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_FILE_WITNESS_BINARY"),
        "candidate FILE binary required",
    )
    def test_actual_six_pairs(self):
        binary = os.environ["SCHED_FLOW_FILE_WITNESS_BINARY"]
        args = fixture()
        cpu = min(os.sched_getaffinity(0))
        args["controls"]["cpu"] = cpu
        args["plan"]["geometry"].update(placement=[cpu], measurement_ns=50000000)
        adapter = args["adapter"]
        for i, slot in enumerate(args["plan"]["slots"]):
            trace = adapter["generate"](
                "file",
                seed=29 + i,
                count=1,
                spacing_ns=1000000,
                window_ns=50000000,
                deadline_ns=15000000,
            )
            slot["blocks"][0]["trace"] = trace
            args["ledger_pins"][i]["blocks"][0] = digest(file_arm._render(trace))
            for arm, mode in file_arm.CONTRAST.items():
                proc = subprocess.run(
                    [binary, "file", mode, str(cpu), "--input-witness"],
                    input=adapter["native_input"](trace),
                    text=True,
                    capture_output=True,
                    check=True,
                    timeout=15,
                )
                raw = proc.stdout.encode()
                args["captures"][i]["arms"][arm][0] = raw
                args["pins"][i]["arms"][arm][0] = digest(raw)
        result = file_arm.assemble(**args)
        self.assertEqual(len(result["slots"]), 6)
