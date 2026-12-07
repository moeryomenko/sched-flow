import copy
import hashlib
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import native_matrix
import scan_arm
import scan_matrix
import test_scan_diagnostic
import scan
from test_smt_arm import data as smt_data


def fixture():
    sample = test_scan_diagnostic.ScanDiagnosticTests()
    sample.setUp()
    slots, ledger_pins, pins, captures = [], [], [], []
    for i in range(6):
        trace = copy.deepcopy(sample.trace)
        trace["seed"] += i
        identity = dict(
            id=f"s{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(identity, blocks=[dict(trace=trace)]))
        ledger_pins.append(
            dict(identity, blocks=[hashlib.sha256(scan_arm._render(trace)).hexdigest()])
        )
        hashes, bodies = {}, {}
        for arm in ("fixed", "candidate"):
            raw = copy.deepcopy(sample.run)
            if arm == "candidate":
                raw["policy"].update(
                    setting="observe", root_rate=None, startup_root_credits=[0] * 4
                )
            raw["input_witness"] = dict(
                format="scan-input-v1",
                window_ns=trace["window_ns"],
                seed=trace["seed"],
                elements=trace["elements"],
                buffer_elements=trace["buffer_elements"],
                count=len(trace["offers"]),
                offers=[
                    {k: row[k] for k in ("id", "offer_ns", "start_index")}
                    for row in trace["offers"]
                ],
            )
            encoded = json.dumps(raw, separators=(",", ":")).encode()
            hashes[arm], bodies[arm] = [hashlib.sha256(encoded).hexdigest()], [encoded]
        pins.append(dict(identity, arms=hashes))
        captures.append(dict(identity, arms=bodies))
    geometry = dict(
        blocks=1,
        offers_per_block={"scan": 3},
        warmup_ns=1,
        measurement_ns=100,
        drain_ns=1,
        quiescence_ns=1,
        placement=[2],
        file_bytes=100000,
        record_bytes=100000,
        memory_bytes=1000000,
        scratch_bytes=1000,
    )
    plan = dict(
        version=1,
        phase="calibration",
        cell=["scan", "sequential-scan", "nominal"],
        geometry=geometry,
        slots=slots,
    )
    cell = dict(
        plan=plan,
        ledger_pins=ledger_pins,
        pins=pins,
        captures=captures,
        budget=1000000,
        policy_controls=sample.controls,
    )
    limits = dict(
        blocks=6,
        offers=18,
        duration_ns=12000000012,
        file_bytes=600000,
        record_bytes=600000,
        memory_bytes=1000000,
        scratch_bytes=10000,
    )
    return cell, limits, sample


class ScanMatrixTest(unittest.TestCase):
    def run_matrix(self, cells, limits, sample):
        expected = [
            dict(phase=c["plan"]["phase"], cell=c["plan"]["cell"]) for c in cells
        ]
        return scan_matrix.assemble(
            expected,
            cells,
            limits,
            dict(bytes=2000000, smt_records=10000),
            ledger=sample.bounds["ledger"],
            pressure={},
            native_blocks=test_scan_diagnostic.native_blocks,
            native_policy={},
        )

    def test_scan_and_smt_matrix_with_fixed_and_observe(self):
        cell, limits, sample = fixture()
        plan, _, contrast, pins, captures, budget = smt_data()
        smt = dict(
            plan=plan, contrast=contrast, pins=pins, captures=captures, budget=budget
        )
        result = self.run_matrix([cell, smt], limits, sample)
        self.assertEqual(len(result["cells"]), 2)
        arms = result["cells"][0]["slots"][0]["arms"]
        self.assertEqual(arms["fixed"][0]["replay"]["policy"]["admission"], "fixed")
        self.assertEqual(
            arms["candidate"][0]["replay"]["policy"]["admission"], "observe"
        )

    def test_matrix_preflights_order_work_and_pins_before_capture_decode(self):
        for change in (
            lambda c: c["ledger_pins"].reverse(),
            lambda c: c["ledger_pins"][0]["blocks"].__setitem__(0, "0" * 64),
            lambda c: c["plan"]["slots"][1]["blocks"].__setitem__(
                0, copy.deepcopy(c["plan"]["slots"][0]["blocks"][0])
            ),
            lambda c: c["captures"][1]["arms"].update(
                fixed=c["captures"][0]["arms"]["fixed"]
            ),
            lambda c: c["plan"]["geometry"].update(offers_per_block={"scan": 2}),
        ):
            cell, limits, sample = fixture()
            change(cell)
            with self.subTest(change=change), patch.object(
                test_scan_diagnostic.native_blocks, "read_json"
            ) as read:
                with self.assertRaises(ValueError):
                    self.run_matrix([cell], limits, sample)
                read.assert_not_called()

    def test_invalid_controls_rejected_before_decode(self):
        for change in (
            lambda c: c.update(cache="unknown"),
            lambda c: c.update(target_llc_bytes=True),
            lambda c: c.update(defer_trace_drain=1),
        ):
            cell, limits, sample = fixture()
            change(cell["policy_controls"])
            with self.subTest(change=change), patch.object(
                test_scan_diagnostic.native_blocks, "read_json"
            ) as read:
                with self.assertRaises(ValueError):
                    self.run_matrix([cell], limits, sample)
                read.assert_not_called()

    def test_rejects_reused_work_across_cells_before_decode(self):
        first, limits, sample = fixture()
        second = copy.deepcopy(first)
        second["plan"]["cell"][1] = "different-case"
        with patch.object(test_scan_diagnostic.native_blocks, "read_json") as read:
            with self.assertRaisesRegex(ValueError, "reused effective block"):
                self.run_matrix([first, second], limits, sample)
            read.assert_not_called()

    def test_rejects_reused_work_across_phases_before_decode(self):
        calibration, limits, sample = fixture()
        held = copy.deepcopy(calibration)
        held["plan"]["phase"] = "held-out"
        template = held["plan"]["slots"][0]
        held["plan"]["slots"] = []
        for i in range(18):
            slot = copy.deepcopy(template)
            slot.update(
                id=f"h{i}",
                coordinate=i,
                order="fixed-first" if i % 2 == 0 else "candidate-first",
            )
            slot["blocks"][0]["trace"]["seed"] += i
            held["plan"]["slots"].append(slot)
        limits.update(blocks=18, offers=54, file_bytes=1800000, record_bytes=1800000)
        with patch.object(test_scan_diagnostic.native_blocks, "read_json") as read:
            with self.assertRaisesRegex(ValueError, "reused effective block"):
                self.run_matrix([calibration, held], limits, sample)
            read.assert_not_called()

    def test_witness_tamper_and_policy_swap_fail(self):
        for change in (
            lambda r: r["input_witness"].update(seed=999),
            lambda r: r["policy"].update(setting="observe"),
        ):
            cell, limits, sample = fixture()
            raw = json.loads(cell["captures"][0]["arms"]["fixed"][0])
            change(raw)
            raw = json.dumps(raw).encode()
            cell["captures"][0]["arms"]["fixed"][0] = raw
            cell["pins"][0]["arms"]["fixed"][0] = hashlib.sha256(raw).hexdigest()
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.run_matrix([cell], limits, sample)

    def test_legacy_matrix_stays_closed_to_scan(self):
        cell, limits, sample = fixture()
        with self.assertRaises(ValueError):
            native_matrix.assemble(
                [dict(phase="calibration", cell=cell["plan"]["cell"])],
                [cell],
                limits,
                dict(bytes=2000000, smt_records=10000),
                pressure={},
                native_blocks={},
                native_policy={},
            )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SCAN_WITNESS_BINARY"),
        "candidate scan binary required",
    )
    def test_native_scan_all_slots_both_policy_arms(self):
        binary = os.environ["SCHED_FLOW_SCAN_WITNESS_BINARY"]
        cell, limits, sample = fixture()
        cpu = min(os.sched_getaffinity(0))
        cell["plan"]["geometry"].update(placement=[cpu], measurement_ns=20000000)
        cell["policy_controls"].update(cpu=cpu)
        llc = test_scan_diagnostic.native_blocks.scan_placement(
            cpu, "fits-llc", 4 * 65536
        )
        cell["policy_controls"]["target_llc_bytes"] = llc["bytes"]
        for index, slot in enumerate(cell["plan"]["slots"]):
            trace = scan.generate(
                seed=19 + index,
                count=3,
                spacing_ns=1000000,
                window_ns=20000000,
                elements=32,
                buffer_elements=65536,
            )
            slot["blocks"][0]["trace"] = trace
            cell["ledger_pins"][index]["blocks"][0] = hashlib.sha256(
                scan_arm._render(trace)
            ).hexdigest()
            for arm in ("fixed", "candidate"):
                command = [
                    binary,
                    str(cpu),
                    "cold",
                    str(llc["line_bytes"]),
                    "--input-witness",
                ]
                if arm == "fixed":
                    command.append("--fixed-admission")
                capture = subprocess.run(
                    command,
                    input=scan.native_input(trace),
                    text=True,
                    capture_output=True,
                    check=True,
                    timeout=15,
                )
                raw = json.loads(capture.stdout)
                raw["llc"] = llc
                encoded = json.dumps(raw).encode()
                cell["captures"][index]["arms"][arm][0] = encoded
                cell["pins"][index]["arms"][arm][0] = hashlib.sha256(
                    encoded
                ).hexdigest()
        result = self.run_matrix([cell], limits, sample)
        self.assertEqual(len(result["cells"][0]["slots"]), 6)
