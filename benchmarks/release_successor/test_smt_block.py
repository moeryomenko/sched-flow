"""Synthetic controls for bounded successor SMT replay, not lab evidence."""

import copy
import hashlib
import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from test_saturated_audit import smoke
from smt_block import SCOPE, verified_block


def fixture():
    rows = smoke()
    rows[0].update(
        mode="open-loop",
        open_loop_version=1,
        seed=42,
        footprint_kib=0,
        start_ns=19,
        end_ns=1_000_000_019,
        offered_per_core_per_second=1,
        offer_deadline_ns=4_000_000,
        background_cpu=-1,
    )
    rows[1]["footprint_bytes"] = 0
    controls = dict(
        scope=SCOPE,
        policy="fixed1",
        workload="scalar-integer",
        seed=42,
        footprint_kib=0,
        steps=25,
        ves_percent=0,
        offered_per_core_per_second=1,
        offer_deadline_ns=4_000_000,
        warmup_ns=0,
        measurement_ns=1_000_000_000,
        background_mib_per_second=0,
        background_cpu=-1,
        coordinator=1,
        coordinator_shared=False,
        cores=[dict(primary=0, peer=8, auxiliary_cpu=9)],
    )
    return rows, controls


def raw(rows):
    return b"".join(
        json.dumps(row, separators=(",", ":")).encode() + b"\n" for row in rows
    )


def replay(rows, controls, policies=("fixed1",)):
    data = raw(rows)
    return verified_block(data, hashlib.sha256(data).hexdigest(), controls, policies)


class SmtBlockTest(unittest.TestCase):
    def test_exact_audited_offer_and_occupancy(self):
        rows, controls = fixture()
        report = replay(rows, controls)
        self.assertEqual(report["offers"], rows[2:])
        self.assertEqual(
            report["measurement_window_ns"], (rows[0]["start_ns"], rows[0]["end_ns"])
        )
        self.assertEqual(report["audit"]["cores"][0]["scheduled_offers"], 1)
        self.assertFalse(report["audit"]["queue_saturation_observed"])
        self.assertEqual(report["audit"]["status"], "unqualified")

    def test_returns_exact_offers_in_schedule_order(self):
        rows, controls = fixture()
        rows[0]["offered_per_core_per_second"] = 2
        controls["offered_per_core_per_second"] = 2
        rows[1]["missed"] = 1
        drop = dict(
            type="offer_drop",
            core=0,
            offer=2,
            **{"class": "ts"},
            scheduled_ns=500_000_019,
            decided_ns=1_000_000_019,
            disposition="cutoff",
        )
        rows.insert(2, drop)
        result = replay(rows, controls)
        self.assertEqual(result["offers"], [rows[3], drop])
        self.assertEqual(
            result["audit"]["cores"][0]["classes"]["ts"]["measurement_offers"],
            {"on_time": 1, "cutoff": 1},
        )

    def test_digest_schema_scope_and_policy_fail_closed(self):
        rows, controls = fixture()
        data = raw(rows)
        with self.assertRaisesRegex(ValueError, "digest mismatch"):
            verified_block(
                data + b" ", hashlib.sha256(data).hexdigest(), controls, ("fixed1",)
            )
        for field, value in (
            ("scope", "smoke"),
            ("policy", "fixed2"),
            ("workload", "mixed"),
            ("steps", 26),
            ("seed", 43),
            ("warmup_ns", 1),
            ("measurement_ns", 2),
            ("offer_deadline_ns", 10_000_000),
            ("offered_per_core_per_second", 2),
            ("coordinator", 3),
            ("coordinator_shared", True),
            ("background_cpu", 2),
        ):
            changed = copy.deepcopy(controls)
            changed[field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                replay(rows, changed)
        changed = copy.deepcopy(controls)
        changed["cores"][0]["peer"] = 7
        with self.assertRaises(ValueError):
            replay(rows, changed)
        with self.assertRaises(ValueError):
            replay(rows, controls, ("adaptive",))
        for field, value in (
            ("mode", "smoke"),
            ("open_loop_version", None),
            ("offer_deadline_ns", 10_000_000),
        ):
            changed = copy.deepcopy(rows)
            changed[0][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                replay(changed, controls)

    def test_event_tamper_and_invalid_json_fail(self):
        rows, controls = fixture()
        rows[1]["footprint_bytes"] = 64
        with self.assertRaises(ValueError):
            replay(rows, controls)
        rows[1]["footprint_bytes"] = 0
        for key, value in (
            ("entry_cpu", 99),
            ("phase", 1),
            ("scheduled_ns", 20),
            ("class", "ves"),
        ):
            changed = copy.deepcopy(rows)
            changed[2][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                replay(changed, controls)
        with patch("smt_block.MAX_BYTES", 4), self.assertRaises(ValueError):
            replay(rows, controls)
        with patch("smt_block.MAX_RECORDS", 2), self.assertRaises(ValueError):
            replay(rows, controls)
        for data in (b'{"type":"trial","type":"trial"}\n', b"{}", b"\n"):
            with self.assertRaises(ValueError):
                verified_block(
                    data, hashlib.sha256(data).hexdigest(), controls, ("fixed1",)
                )


if __name__ == "__main__":
    unittest.main()
