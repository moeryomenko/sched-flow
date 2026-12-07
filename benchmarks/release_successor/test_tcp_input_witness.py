import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

import tcp_input_witness

BENCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCH))
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks
import test_io_workloads

ADAPTER = runpy.run_path(str(BENCH / "io-workloads" / "replay.py"))


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


def pin(raw):
    return hashlib.sha256(raw).hexdigest()


class TcpInputWitnessTest(unittest.TestCase):
    def setUp(self):
        trace, capture = test_io_workloads.NativeCaptureCliTests().tcp_fixture()
        capture["process_lifetime_usage"] = dict(
            user_us=1, system_us=1, peak_rss_bytes=1, minor_faults=0, major_faults=0
        )
        capture["input_witness"] = dict(
            format="tcp-input-v1",
            frame_recipe="tcp-frame-257-v1",
            window_ns=trace["window_ns"],
            seed=trace["seed"],
            count=len(trace["offers"]),
            offers=[
                {key: row[key] for key in ("id", "offer_ns", "deadline_ns")}
                for row in trace["offers"]
            ],
        )
        self.trace, self.capture = trace, capture

    def inspect(self, trace, capture, **overrides):
        ledger, raw = encoded(trace), encoded(capture)
        args = dict(
            ledger_bytes=ledger,
            ledger_sha256=pin(ledger),
            capture_bytes=raw,
            capture_sha256=pin(raw),
            max_ledger_bytes=100000,
            max_capture_bytes=100000,
            max_offers=64,
            max_window_ns=5000000000,
            adapter=ADAPTER,
            native_blocks=native_blocks,
            cpu=4,
            arm="multishot",
        )
        args.update(overrides)
        return tcp_input_witness.inspect(**args)

    def test_pinned_input_and_frozen_fallback_audit(self):
        result = self.inspect(self.trace, self.capture)
        self.assertEqual(result["input_binding"], "producer-parsed-input-v1")
        self.assertEqual(result["effective"]["backend"], "one-shot")
        self.assertEqual(result["status"], "backend-fallback")

    def test_witness_tamper_missing_scope_and_bounds(self):
        changes = (
            lambda w: w.update(seed=w["seed"] + 256),
            lambda w: w.update(frame_recipe="other"),
            lambda w: w.update(count=True),
            lambda w: w["offers"][0].update(deadline_ns=71),
            lambda w: w["offers"][0].update(offer_ns=True),
            lambda w: w["offers"].reverse(),
            lambda w: w.update(extra=1),
        )
        for change in changes:
            broken = copy.deepcopy(self.capture)
            change(broken["input_witness"])
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect(self.trace, broken)
        missing = copy.deepcopy(self.capture)
        del missing["input_witness"]
        with self.assertRaises(ValueError):
            self.inspect(self.trace, missing)
        for opts in (
            dict(ledger_sha256="0" * 64),
            dict(capture_sha256="0" * 64),
            dict(max_offers=2),
            dict(max_window_ns=99),
            dict(cpu=5),
            dict(arm="one-shot"),
        ):
            with self.subTest(options=opts), self.assertRaises(ValueError):
                self.inspect(self.trace, self.capture, **opts)

    def test_duplicate_json_rejected(self):
        raw = b'{"input_witness":{},"input_witness":{}}'
        with self.assertRaises(ValueError):
            self.inspect(
                self.trace, self.capture, capture_bytes=raw, capture_sha256=pin(raw)
            )

    def test_non_object_and_excessive_bounds_fail(self):
        for raw in (b"null", b"[]"):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                self.inspect(
                    self.trace, self.capture, capture_bytes=raw, capture_sha256=pin(raw)
                )
        for options in (
            dict(max_ledger_bytes=1048577),
            dict(max_capture_bytes=16777217),
        ):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.inspect(self.trace, self.capture, **options)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_TCP_WITNESS_BINARY"), "candidate TCP binary required"
    )
    def test_real_native_arms_and_default_schema(self):
        candidate = os.environ["SCHED_FLOW_TCP_WITNESS_BINARY"]
        baseline = os.environ["SCHED_FLOW_TCP_BASELINE_BINARY"]
        cpu = min(os.sched_getaffinity(0))
        trace = ADAPTER["generate"](
            "tcp",
            seed=29,
            count=3,
            spacing_ns=1000000,
            window_ns=50000000,
            deadline_ns=15000000,
        )
        script = ADAPTER["native_input"](trace)

        def run(binary, arm, witnessed):
            command = [binary, "tcp", arm, str(cpu)]
            if witnessed:
                command.append("--input-witness")
            result = subprocess.run(
                command,
                input=script,
                text=True,
                capture_output=True,
                check=True,
                timeout=15,
            )
            return json.loads(result.stdout)

        for arm in ("one-shot", "multishot"):
            old = run(baseline, arm, False)
            legacy = run(candidate, arm, False)
            witnessed = run(candidate, arm, True)
            self.assertNotIn("input_witness", old)
            self.assertNotIn("input_witness", legacy)
            self.assertEqual(set(old), set(legacy))
            self.assertEqual(set(witnessed) - {"input_witness"}, set(legacy))
            result = self.inspect(trace, witnessed, cpu=cpu, arm=arm)
            self.assertEqual(result["input_binding"], "producer-parsed-input-v1")
            self.assertEqual(result["requested_arm"], arm)
