import copy
import hashlib
import json
import os
import tempfile
import unittest
from pathlib import Path

import scoring
from test_plan_binding import prepare, score
from test_whole_arm_score import fixture


def encoded(value):
    return json.dumps(value).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


class CellReplayTest(unittest.TestCase):
    def test_synthetic_frozen_scorer_and_independent_pins(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            plan, receipts = fixture(directory, count=1, repeats=6, reserves=0)
            _, cell = prepare()
            plan_bytes = encoded(plan)
            plan_hash = digest(plan_bytes)
            cell.update(score_plan_sha256=plan_hash, geometry=plan["primary"][0]["arm_descriptor"]["geometry"], controls=plan["settings"], classes=plan["classes"], objective=plan["objective"])
            receipts["plan_sha256"] = plan_hash
            receipts_bytes = encoded(receipts)
            artifact = {"revision": "x", "tree": "y", "binaries": {}, "dependencies": {}}
            capture = dict(host_id="host", boot_id="boot", cgroup_id="group", cpus=[1, 2], memory_max_bytes=1, memory_swap_max_bytes=0, scratch_max_bytes=1, network="none")
            pins = {(s["id"], arm): receipts["pairs"].get(s["id"], {}).get(arm, {}).get("sha256") for s in plan["primary"] for arm in ("fixed", "candidate")}
            evidence = dict(format="release-evidence-v3", family=cell["family"], case=cell["case"], load=cell["load"], phase="calibration", score_plan_sha256=plan_hash, receipts_sha256=digest(receipts_bytes), qualification_sha256=None, build_receipt_sha256="b" * 64, manifest_sha256="a" * 64, artifact_scope=artifact, capture_scope=capture, attempts=[dict(slot_id=s["id"], order=s["order"], descriptor_sha256=s["ledger_sha256"], fixed_sha256=pins[(s["id"], "fixed")], candidate_sha256=pins[(s["id"], "candidate")]) for s in plan["primary"]])
            evidence_bytes = encoded(evidence)
            fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
            try:
                args = dict(scorer=score, evidence_bytes=evidence_bytes, evidence_sha256=digest(evidence_bytes), plan_bytes=plan_bytes, plan_sha256=plan_hash, receipts_bytes=receipts_bytes, receipts_sha256=digest(receipts_bytes), cell=cell, phase="calibration", expected_cell=(cell["family"], cell["case"], cell["load"]), manifest_sha256="a" * 64, build_receipt_sha256="b" * 64, build=None, artifact_scope=artifact, capture_scope=capture, arm_binary_roles={}, directory_fd=fd, capture_pins=pins, max_capture_bytes=1000000, max_total_bytes=20000000, synthetic_test=True)
                report = scoring.replay_cell(**args)
                self.assertEqual(report, scoring.score_verified_spool(score, scoring.validate_score_plan(score, plan_bytes, plan_hash, cell, "calibration", args["expected_cell"], None, synthetic_test=True), receipts, fd, {key: value for key, value in pins.items() if value is not None}, 1000000, 20000000))
                self.assertEqual(report["format"], "paired-score-report-v1")
                self.assertEqual(report["release_status"], "inconclusive")
                utf16 = json.dumps(evidence).encode("utf-16")
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(args | {"evidence_bytes": utf16, "evidence_sha256": digest(utf16)}))
                for key in ("evidence_sha256", "plan_sha256", "receipts_sha256"):
                    with self.subTest(key=key), self.assertRaises(ValueError):
                        scoring.replay_cell(**(args | {key: "0" * 64}))
                bad = dict(pins)
                bad.pop(next(iter(bad)))
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(args | {"capture_pins": bad}))
                for key, value in (("host_id", "INVALID"), ("boot_id", ""),
                                   ("cpus", [2, 1]), ("cpus", [1, 1]),
                                   ("cpus", [True]), ("memory_max_bytes", -1),
                                   ("scratch_max_bytes", True), ("network", "private-netns-ipv4-loopback"),
                                   ("unknown", 1)):
                    bad_scope = dict(capture, **{key: value})
                    changed = dict(evidence, capture_scope=bad_scope)
                    raw_evidence = encoded(changed)
                    with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                        scoring.replay_cell(**(args | {"capture_scope": bad_scope, "evidence_bytes": raw_evidence, "evidence_sha256": digest(raw_evidence)}))
                tcp_scope = dict(capture, network="private-netns-ipv4-loopback")
                tcp_evidence = dict(evidence, family="ordinary-tcp", capture_scope=tcp_scope)
                tcp_raw = encoded(tcp_evidence)
                tcp_args = args | {"cell": dict(cell, family="ordinary-tcp"), "expected_cell": ("ordinary-tcp", cell["case"], cell["load"]), "capture_scope": tcp_scope, "evidence_bytes": tcp_raw, "evidence_sha256": digest(tcp_raw)}
                self.assertEqual(scoring.replay_cell(**tcp_args)["format"], "paired-score-report-v1")
                tcp_evidence["capture_scope"] = capture
                tcp_raw = encoded(tcp_evidence)
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(tcp_args | {"capture_scope": capture, "evidence_bytes": tcp_raw, "evidence_sha256": digest(tcp_raw)}))
                slot = plan["primary"][0]["id"]
                missing_receipts = copy.deepcopy(receipts)
                del missing_receipts["pairs"][slot]["candidate"]
                missing_raw = encoded(missing_receipts)
                missing_pins = dict(pins)
                missing_pins[(slot, "candidate")] = None
                missing_evidence = copy.deepcopy(evidence)
                missing_evidence["receipts_sha256"] = digest(missing_raw)
                missing_evidence["attempts"][0]["candidate_sha256"] = None
                missing_evidence_raw = encoded(missing_evidence)
                missing_args = args | {"receipts_bytes": missing_raw, "receipts_sha256": digest(missing_raw), "evidence_bytes": missing_evidence_raw, "evidence_sha256": digest(missing_evidence_raw), "capture_pins": missing_pins}
                missing_report = scoring.replay_cell(**missing_args)
                self.assertEqual(missing_report["status"], "inconclusive")
                self.assertEqual(missing_report["primary"][0]["id"], slot)
                self.assertIn("candidate: capture unavailable", missing_report["primary"][0]["reasons"])
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(missing_args | {"capture_pins": pins}))
                bad_receipts = dict(receipts, extra=True)
                raw = encoded(bad_receipts)
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(args | {"receipts_bytes": raw, "receipts_sha256": digest(raw)}))
            finally:
                os.close(fd)


if __name__ == "__main__":
    unittest.main()
