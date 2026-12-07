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
            capture = {"host_id": "test"}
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
                for key in ("evidence_sha256", "plan_sha256", "receipts_sha256"):
                    with self.subTest(key=key), self.assertRaises(ValueError):
                        scoring.replay_cell(**(args | {key: "0" * 64}))
                bad = dict(pins)
                bad.pop(next(iter(bad)))
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(args | {"capture_pins": bad}))
                bad_receipts = dict(receipts, extra=True)
                raw = encoded(bad_receipts)
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(args | {"receipts_bytes": raw, "receipts_sha256": digest(raw)}))
            finally:
                os.close(fd)


if __name__ == "__main__":
    unittest.main()
