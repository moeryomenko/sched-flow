import copy
import hashlib
import json
import os
from pathlib import Path
import unittest
from unittest.mock import patch

import smt_block
import smt_overlap_sidecar as sidecar
import smt_payload
import test_smt_block
import test_smt_overlap


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


class SidecarTest(unittest.TestCase):
    def setUp(self):
        rows, self.controls = test_smt_block.fixture()
        rows[0]["scalar_payload_version"] = 1
        value = smt_payload.payload(self.controls, 0, 1)
        rows[2].update(payload_input=value["input"], payload_output=value["output"])
        self.capture = test_smt_block.raw(rows)
        self.context = dict(
            phase="calibration",
            cell=["saturated-smt", "scalar", "nominal"],
            slot="s0",
            arm="fixed",
            ordinal=0,
        )
        self.windows = [[19, 1000000019]]
        self.assertion = dict(
            format="successor-smt-eligibility-assertion-v1",
            capture_sha256=digest(self.capture),
            context=self.context,
            windows=[
                dict(
                    start_ns=19,
                    end_ns=1000000019,
                    eligibility=[
                        dict(primary=0, peer=8, **{"class": cls}, intervals=[])
                        for cls in ("ts", "ves")
                    ],
                )
            ],
        )

    def inspect(self, assertion=None, **changes):
        if assertion is None:
            assertion = self.assertion
        raw = encoded(assertion)
        args = dict(
            raw=self.capture,
            capture_sha256=digest(self.capture),
            controls=self.controls,
            approved_policies=("fixed1",),
            sidecar=raw,
            sidecar_sha256=digest(raw),
            context=self.context,
            windows=self.windows,
            max_sidecar_bytes=65536,
        )
        args.update(changes)
        return sidecar.inspect(**args)

    def test_exact_pins_empty_unknown_and_missing(self):
        result = self.inspect()
        window = result["windows"][0]
        self.assertEqual(window["status"], "assertion-complete")
        self.assertEqual(window["cores"], [dict(primary=0, peer=8, overlap_ns=0)])
        missing = copy.deepcopy(self.assertion)
        missing["windows"][0]["eligibility"].pop()
        self.assertEqual(self.inspect(missing)["windows"][0]["status"], "unavailable")
        unknown = copy.deepcopy(self.assertion)
        unknown["windows"][0]["eligibility"][1]["intervals"] = None
        self.assertEqual(self.inspect(unknown)["windows"][0]["status"], "unavailable")
        self.assertEqual(
            self.inspect(sidecar=None, sidecar_sha256=None)["windows"][0]["status"],
            "unavailable",
        )
        for kw in (
            dict(sidecar_sha256="0" * 64),
            dict(capture_sha256="0" * 64),
            dict(context=dict(self.context, ordinal=1)),
            dict(windows=[[18, 20]]),
            dict(max_sidecar_bytes=1),
        ):
            with self.subTest(kw=kw), self.assertRaises(ValueError):
                self.inspect(**kw)

    def test_reendorsed_wrong_identity_and_bounds(self):
        for change in (
            lambda a: a.update(capture_sha256="0" * 64),
            lambda a: a["windows"][0]["eligibility"][0].update(peer=9),
            lambda a: a["windows"][0]["eligibility"].append(
                a["windows"][0]["eligibility"][0]
            ),
            lambda a: a["windows"][0]["eligibility"][0].update(intervals=[[20, 20]]),
            lambda a: a["windows"][0]["eligibility"][0].update(
                intervals=[[20, 30], [29, 31]]
            ),
            lambda a: a["windows"][0].update(end_ns=1000000020),
        ):
            value = copy.deepcopy(self.assertion)
            change(value)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect(value)
        with patch.object(sidecar, "MAX_WINDOW_OFFERS", 0), self.assertRaises(
            ValueError
        ):
            self.inspect()

    def test_mixed_overlap_with_modelled_audited_block(self):
        block = test_smt_overlap.block(
            test_smt_overlap.task(0, "ts", 2, 9, 0, 1),
            test_smt_overlap.task(8, "ves", 3, 8, 0, 1),
            test_smt_overlap.task(0, "ves", 11, 12, 4, 7),
        )
        block["measurement_window_ns"] = (0, 10)
        self.windows = [[0, 10]]
        self.assertion["windows"][0].update(start_ns=0, end_ns=10)
        self.assertion["windows"][0]["eligibility"][1]["intervals"] = [[5, 10]]
        with patch.object(
            smt_block, "verified_block", return_value=block
        ), patch.object(smt_payload, "verify", return_value={"checked": 3}):
            result = self.inspect()
        self.assertEqual(result["windows"][0]["cores"][0]["overlap_ns"], 2)
        self.assertNotIn("intervals", result["windows"][0]["cores"][0])

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SMT_CAPTURE"), "native successor capture required"
    )
    def test_native_block(self):
        self.capture = Path(os.environ["SCHED_FLOW_SMT_CAPTURE"]).read_bytes()
        rows = [json.loads(line) for line in self.capture.splitlines()]
        trial, core = rows[:2]
        self.controls = dict(
            scope=smt_block.SCOPE,
            cores=[{k: core[k] for k in ("primary", "peer", "auxiliary_cpu")}],
            warmup_ns=trial["start_ns"] - trial["origin_ns"],
            measurement_ns=trial["end_ns"] - trial["start_ns"],
            **{k: trial[k] for k in smt_block.TRIAL_FIELDS}
        )
        self.windows = [[trial["start_ns"], trial["end_ns"]]]
        self.assertion.update(
            capture_sha256=digest(self.capture),
            windows=[
                dict(
                    start_ns=trial["start_ns"],
                    end_ns=trial["end_ns"],
                    eligibility=[
                        dict(
                            primary=core["primary"],
                            peer=core["peer"],
                            **{"class": cls},
                            intervals=[]
                        )
                        for cls in ("ts", "ves")
                    ],
                )
            ],
        )
        result = self.inspect()
        self.assertEqual(result["windows"][0]["status"], "assertion-complete")
        self.assertGreater(result["payload_checked"], 0)
