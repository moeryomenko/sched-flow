import copy
import hashlib
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import tcp_arm
import test_tcp_input_witness


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


def fixture(phase="calibration"):
    sample = test_tcp_input_witness.TcpInputWitnessTest()
    sample.setUp()
    slots, ledger_pins, pins, captures = [], [], [], []
    count = 6 if phase == "calibration" else 18
    for i in range(count):
        trace = copy.deepcopy(sample.trace)
        trace["seed"] += i
        identity = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(identity, blocks=[dict(trace=trace)]))
        ledger_pins.append(dict(identity, blocks=[digest(tcp_arm._render(trace))]))
        hashes, bodies = {}, {}
        for arm in ("fixed", "candidate"):
            raw = copy.deepcopy(sample.capture)
            raw["input_witness"]["seed"] = trace["seed"]
            if arm == "fixed":
                raw.update(
                    arm="one-shot",
                    requested_backend="one-shot",
                    actual_backend="one-shot",
                    fallback=False,
                )
            data = encoded(raw)
            hashes[arm], bodies[arm] = [digest(data)], [data]
        pins.append(dict(identity, arms=hashes))
        captures.append(dict(identity, arms=bodies))
    geometry = dict(
        blocks=1,
        offers_per_block={"tcp": 3},
        warmup_ns=1,
        measurement_ns=100,
        drain_ns=1,
        quiescence_ns=1,
        placement=[4],
        file_bytes=100000,
        record_bytes=100000,
        memory_bytes=100000,
        scratch_bytes=1000,
    )
    plan = dict(
        version=1,
        phase=phase,
        cell=["ordinary-tcp", "persistent-receive", "nominal"],
        geometry=geometry,
        slots=slots,
    )
    limits = dict(
        blocks=count,
        offers=3 * count,
        duration_ns=1200000012,
        file_bytes=100000 * count,
        record_bytes=100000 * count,
        memory_bytes=100000,
        scratch_bytes=1000,
    )
    return dict(
        plan=plan,
        limits=limits,
        ledger_pins=ledger_pins,
        pins=pins,
        captures=captures,
        budget=1000000,
        controls=dict(cpu=4),
        contrast=dict(tcp_arm.CONTRAST),
        adapter=test_tcp_input_witness.ADAPTER,
        native_blocks=test_tcp_input_witness.native_blocks,
    )


class TcpArmTest(unittest.TestCase):
    def test_effective_projection_contains_actual_frame_bytes(self):
        args = fixture()
        plan = args["plan"]
        result = tcp_arm._project(plan, plan["slots"][0]["blocks"][0], args["adapter"])
        frame = bytes.fromhex(result["offers"][0]["frame_hex"])
        self.assertEqual(len(frame), 257)
        self.assertEqual((frame[0], frame[1], frame[16]), (0, 60, 26))

    def test_held_out_includes_both_reserve_orders(self):
        result = tcp_arm.assemble(**fixture("held-out"))
        self.assertEqual(len(result["slots"]), 18)
        self.assertEqual(
            [slot["order"] for slot in result["slots"][-2:]],
            ["fixed-first", "candidate-first"],
        )

    def test_paired_fallback_is_unavailable(self):
        result = tcp_arm.assemble(**fixture())
        self.assertEqual(len(result["slots"]), 6)
        self.assertEqual(result["slots"][0]["comparison"], "unavailable")
        self.assertEqual(
            result["slots"][0]["arms"]["fixed"][0]["replay"]["effective"]["backend"],
            "one-shot",
        )

    def test_fallback_with_overwritten_status_stays_unavailable(self):
        args = fixture()
        raw = json.loads(args["captures"][0]["arms"]["candidate"][0])
        raw["lost_records"] = 1
        blob = encoded(raw)
        args["captures"][0]["arms"]["candidate"][0] = blob
        args["pins"][0]["arms"]["candidate"][0] = digest(blob)
        report = tcp_arm.assemble(**args)["slots"][0]
        self.assertEqual(
            report["arms"]["candidate"][0]["replay"]["status"], "trace-loss"
        )
        self.assertEqual(report["comparison"], "unavailable")

    def test_multishot_no_fallback_is_not_scored(self):
        args = fixture()
        for captured, pinned in zip(args["captures"], args["pins"], strict=True):
            raw = json.loads(captured["arms"]["candidate"][0])
            raw.update(actual_backend="multishot", fallback=False)
            blob = encoded(raw)
            captured["arms"]["candidate"][0] = blob
            pinned["arms"]["candidate"][0] = digest(blob)
        result = tcp_arm.assemble(**args)
        self.assertEqual(result["slots"][0]["comparison"], "not-scored")

    def test_rejects_relabel_only_work_and_bad_metadata_before_decode(self):
        for change in (
            lambda a: a["plan"]["slots"][1]["blocks"][0]["trace"].update(
                seed=a["plan"]["slots"][0]["blocks"][0]["trace"]["seed"] + 256
            ),
            lambda a: a["plan"]["slots"][1]["blocks"][0]["trace"].update(
                seed=a["plan"]["slots"][0]["blocks"][0]["trace"]["seed"],
                offers=[
                    row | {"deadline_ns": row["deadline_ns"] + 1}
                    for row in a["plan"]["slots"][0]["blocks"][0]["trace"]["offers"]
                ],
            ),
            lambda a: a["ledger_pins"].reverse(),
            lambda a: a["pins"][0]["arms"]["fixed"].__setitem__(0, "0" * 64),
            lambda a: a["captures"][1]["arms"].update(
                fixed=a["captures"][0]["arms"]["fixed"]
            ),
            lambda a: a["controls"].update(cpu=True),
            lambda a: a["contrast"].update(candidate="one-shot"),
            lambda a: a.update(budget=1),
        ):
            args = fixture()
            change(args)
            with self.subTest(change=change), patch.object(
                args["native_blocks"], "read_json"
            ) as read:
                with self.assertRaises(ValueError):
                    tcp_arm.assemble(**args)
                read.assert_not_called()

    def test_reendorsed_equivalent_effective_work_fails_before_decode(self):
        args = fixture()
        original = args["plan"]["slots"][0]["blocks"][0]["trace"]
        trace = copy.deepcopy(original)
        trace["seed"] += 256
        for row in trace["offers"]:
            row["deadline_ns"] += 1
        args["plan"]["slots"][1]["blocks"][0]["trace"] = trace
        args["ledger_pins"][1]["blocks"][0] = digest(tcp_arm._render(trace))
        for arm in ("fixed", "candidate"):
            raw = json.loads(args["captures"][1]["arms"][arm][0])
            raw["input_witness"]["seed"] = trace["seed"]
            for row in raw["input_witness"]["offers"]:
                row["deadline_ns"] += 1
            blob = encoded(raw)
            args["captures"][1]["arms"][arm][0] = blob
            args["pins"][1]["arms"][arm][0] = digest(blob)
        with patch.object(args["native_blocks"], "read_json") as read:
            with self.assertRaisesRegex(ValueError, "reused effective block"):
                tcp_arm.assemble(**args)
            read.assert_not_called()

    def test_reendorsed_wrong_witness_or_backend_rejected(self):
        for change in (
            lambda r: r["input_witness"].update(seed=999),
            lambda r: r.update(requested_backend="one-shot"),
        ):
            args = fixture()
            raw = json.loads(args["captures"][0]["arms"]["candidate"][0])
            change(raw)
            blob = encoded(raw)
            args["captures"][0]["arms"]["candidate"][0] = blob
            args["pins"][0]["arms"]["candidate"][0] = digest(blob)
            with self.subTest(change=change), self.assertRaises(ValueError):
                tcp_arm.assemble(**args)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_TCP_WITNESS_BINARY"), "candidate TCP binary required"
    )
    def test_actual_six_pairs(self):
        binary = os.environ["SCHED_FLOW_TCP_WITNESS_BINARY"]
        args = fixture()
        cpu = min(os.sched_getaffinity(0))
        args["controls"]["cpu"] = cpu
        args["plan"]["geometry"].update(placement=[cpu], measurement_ns=50000000)
        adapter = args["adapter"]
        for i, slot in enumerate(args["plan"]["slots"]):
            trace = adapter["generate"](
                "tcp",
                seed=29 + i,
                count=3,
                spacing_ns=1000000,
                window_ns=50000000,
                deadline_ns=15000000,
            )
            slot["blocks"][0]["trace"] = trace
            args["ledger_pins"][i]["blocks"][0] = digest(tcp_arm._render(trace))
            for arm, mode in tcp_arm.CONTRAST.items():
                proc = subprocess.run(
                    [binary, "tcp", mode, str(cpu), "--input-witness"],
                    input=adapter["native_input"](trace),
                    text=True,
                    capture_output=True,
                    check=True,
                    timeout=15,
                )
                raw = proc.stdout.encode()
                args["captures"][i]["arms"][arm][0] = raw
                args["pins"][i]["arms"][arm][0] = digest(raw)
        result = tcp_arm.assemble(**args)
        self.assertEqual(len(result["slots"]), 6)
