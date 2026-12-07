import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

import file_input_witness

BENCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCH))
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks

ADAPTER = runpy.run_path(str(BENCH / "io-workloads" / "replay.py"))


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


def pin(value):
    return hashlib.sha256(value).hexdigest()


class FileInputWitnessTest(unittest.TestCase):
    def setUp(self):
        trace = ADAPTER["generate"]("file", count=1, window_ns=100)
        witness = dict(
            format="file-input-v1",
            source_recipe="file-affine-f32-v1",
            window_ns=trace["window_ns"],
            seed=trace["seed"],
            count=1,
            offers=[
                {k: row[k] for k in ("id", "offer_ns", "deadline_ns")}
                for row in trace["offers"]
            ],
        )
        capture = dict(
            workload="file",
            arm="fixed",
            cpu=4,
            backend="managed-buffered-file-avx2",
            runtime_backing_bytes=4096,
            runtime_threads=0,
            scratch_file_bytes=8192,
            max_fixture_descriptors=4,
            max_active_flows=1,
            arena_capacity_bytes=8192,
            peak_retained_bytes=0,
            verified_writes=0,
            trace_losses=0,
            runtime_counts=dict(offered=0, accepted=0, rejected=0, delivered=0),
            offers=[dict(id=0, confirmed_bytes=0, error=0)],
            file_stages=[
                dict(
                    id=0,
                    readback_verified=True,
                    confirmed_read_bytes=0,
                    readback_ns=125,
                )
            ],
            runtime_trace=[],
            shutdown_ns=110,
            joined_ns=115,
            reclaimed_ns=120,
            mailbox_slots=1,
            policy=dict(setting="yield-poll", acquires=0, yields=0),
            process_lifetime_usage=dict(
                user_us=1, system_us=1, peak_rss_bytes=1, minor_faults=0, major_faults=0
            ),
            input_witness=witness,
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
            arm="fixed",
        )
        args.update(overrides)
        return file_input_witness.inspect(**args)

    def test_exact_pinned_witness_and_policy(self):
        result = self.inspect(self.trace, self.capture)
        self.assertEqual(result["input_binding"], "producer-parsed-input-v1")
        self.assertEqual(result["effective"]["mailbox"], "yield-poll")
        self.assertEqual(result["status"], "policy-not-exercised")
        wait = copy.deepcopy(self.capture)
        wait.update(
            arm="wait-for-offer",
            policy=dict(setting="wait-for-offer", acquires=1, yields=0),
        )
        result = self.inspect(self.trace, wait, arm="wait-for-offer")
        self.assertEqual(result["effective"]["mailbox"], "wait-for-offer")

    def test_rejects_reendorsed_wrong_witness_and_policy(self):
        changes = (
            lambda r: r.pop("input_witness"),
            lambda r: r["input_witness"].update(
                seed=r["input_witness"]["seed"] + (1 << 24)
            ),
            lambda r: r["input_witness"].update(source_recipe="wrong"),
            lambda r: r["input_witness"].update(count=True),
            lambda r: r["input_witness"]["offers"][0].update(deadline_ns=1),
            lambda r: r["policy"].update(setting="wait-for-offer"),
            lambda r: r["policy"].update(acquires=1),
            lambda r: r.update(cpu=5),
        )
        for change in changes:
            broken = copy.deepcopy(self.capture)
            change(broken)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect(self.trace, broken)
        for options in (
            dict(ledger_sha256="0" * 64),
            dict(capture_sha256="0" * 64),
            dict(max_offers=0),
            dict(max_window_ns=99),
            dict(arm="repeat"),
            dict(max_ledger_bytes=1048577),
            dict(max_capture_bytes=16777217),
        ):
            with self.subTest(options=options), self.assertRaises(ValueError):
                self.inspect(self.trace, self.capture, **options)
        for raw in (b"null", b"[]", b'{"input_witness":{},"input_witness":{}}'):
            with self.subTest(raw=raw), self.assertRaises(ValueError):
                self.inspect(
                    self.trace, self.capture, capture_bytes=raw, capture_sha256=pin(raw)
                )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_FILE_WITNESS_BINARY"),
        "candidate FILE binary required",
    )
    def test_actual_both_arms_default_and_tcp_parity(self):
        binary = os.environ["SCHED_FLOW_FILE_WITNESS_BINARY"]
        baseline = os.environ["SCHED_FLOW_FILE_BASELINE_BINARY"]
        cpu = min(os.sched_getaffinity(0))
        for kind, arms in (
            ("file", ("fixed", "wait-for-offer")),
            ("tcp", ("one-shot", "multishot")),
        ):
            trace = ADAPTER["generate"](
                kind,
                count=3,
                spacing_ns=1000000,
                window_ns=50000000,
                deadline_ns=15000000,
            )
            wire = ADAPTER["native_input"](trace)

            def run(exe, arm, witnessed):
                command = [exe, kind, arm, str(cpu)]
                if witnessed:
                    command.append("--input-witness")
                result = subprocess.run(
                    command,
                    input=wire,
                    text=True,
                    capture_output=True,
                    check=True,
                    timeout=15,
                )
                return json.loads(result.stdout)

            for arm in arms:
                old, legacy, witnessed = (
                    run(baseline, arm, False),
                    run(binary, arm, False),
                    run(binary, arm, True),
                )
                self.assertNotIn("input_witness", old)
                self.assertNotIn("input_witness", legacy)
                self.assertEqual(set(old), set(legacy))
                self.assertEqual(set(witnessed) - {"input_witness"}, set(legacy))
                if kind == "file":
                    result = self.inspect(trace, witnessed, cpu=cpu, arm=arm)
                    self.assertEqual(
                        result["input_binding"], "producer-parsed-input-v1"
                    )
                    self.assertEqual(
                        result["effective"]["mailbox"],
                        "yield-poll" if arm == "fixed" else "wait-for-offer",
                    )
                else:
                    prior = run(baseline, arm, True)
                    self.assertEqual(prior["input_witness"], witnessed["input_witness"])
