import copy
import hashlib
import json
import os
import subprocess
from pathlib import Path
import sys
import unittest

import scan_diagnostic

BENCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCH))
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks
import scan_ledger
import scan
import test_scan


class ScanDiagnosticTests(unittest.TestCase):
    def setUp(self):
        fixture = test_scan.NativeScorerTests()
        fixture.setUp()
        self.trace, self.run = fixture.trace, fixture.run_data
        self.run.update(
            cpu=2,
            deferred_trace_drain=False,
            cache_preparation=dict(mode="cold", prime_sum=0),
            llc=dict(bytes=4 * 1024 * 1024, level=3, line_bytes=64, shared_cpus=[2]),
            runtime_threads=3,
            runtime_backing_bytes=1000,
            policy=dict(
                setting="fixed",
                root_rate=[1000000] * 4,
                startup_root_credits=[
                    514000000000,
                    257000000000,
                    64000000000,
                    64000000000,
                ],
            ),
        )
        self.controls = dict(
            cpu=2,
            defer_trace_drain=False,
            cache="cold",
            working_set="fits-llc",
            target_llc_bytes=4 * 1024 * 1024,
            policy_evidence_version=1,
        )
        self.bounds = dict(
            ledger=scan_ledger,
            max_offers=3,
            max_window_ns=100,
            max_payload_bytes=1000000,
        )

    def project(self, trace):
        return scan_diagnostic.project(trace, **self.bounds)

    def inspect(self, run, **kwargs):
        raw = json.dumps(run, separators=(",", ":")).encode()
        return scan_diagnostic.inspect(
            self.trace,
            raw,
            hashlib.sha256(raw).hexdigest(),
            native_blocks=native_blocks,
            controls=self.controls,
            arm="fixed",
            max_capture_bytes=100000,
            **self.bounds,
            **kwargs
        )

    def test_projection_uses_effective_inputs_and_bounds(self):
        value = self.project(self.trace)
        equivalent = copy.deepcopy(self.trace)
        equivalent["seed"] += 1 << 24
        equivalent["offers"][0]["deadline_ns"] += 1
        self.assertEqual(value, self.project(equivalent))
        for change in (
            lambda t: t["offers"][0].update(start_index=1),
            lambda t: t.update(seed=t["seed"] + 1),
            lambda t: t["offers"][1].update(offer_ns=1),
        ):
            trace = copy.deepcopy(self.trace)
            change(trace)
            if trace["offers"][1]["offer_ns"] == 1:
                trace["offers"][2]["offer_ns"] = 1
            self.assertNotEqual(value, self.project(trace))
        with self.assertRaises(ValueError):
            scan_diagnostic.project(self.trace, **dict(self.bounds, max_offers=2))
        with self.assertRaises(ValueError):
            scan_diagnostic.project(
                self.trace, **dict(self.bounds, max_payload_bytes=1)
            )

    def test_frozen_scan_policy_and_geometry_audit(self):
        result = self.inspect(self.run)
        self.assertEqual(result["policy"]["admission"], "fixed")
        self.assertEqual(result["input_binding"], "unavailable")
        for change in (
            lambda r: r["policy"].update(setting="observe"),
            lambda r: r["policy"].update(root_rate=None),
            lambda r: r.update(cpu=3),
            lambda r: r["work"].update(bytes_read_per_scan=1),
            lambda r: r["llc"].update(bytes=128),
        ):
            run = copy.deepcopy(self.run)
            change(run)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect(run)
        observe = copy.deepcopy(self.run)
        observe["policy"].update(
            setting="observe", root_rate=None, startup_root_credits=[0] * 4
        )
        raw = json.dumps(observe).encode()
        result = scan_diagnostic.inspect(
            self.trace,
            raw,
            hashlib.sha256(raw).hexdigest(),
            native_blocks=native_blocks,
            controls=self.controls,
            arm="candidate",
            max_capture_bytes=100000,
            **self.bounds
        )
        self.assertEqual(result["policy"]["admission"], "observe")

    def test_rejects_bad_pin_and_duplicate_json(self):
        raw = b'{"x":1,"x":2}'
        with self.assertRaises(ValueError):
            scan_diagnostic.inspect(
                self.trace,
                raw,
                "0" * 64,
                native_blocks=native_blocks,
                controls=self.controls,
                arm="fixed",
                max_capture_bytes=100,
                **self.bounds
            )
        with self.assertRaises(ValueError):
            scan_diagnostic.inspect(
                self.trace,
                raw,
                hashlib.sha256(raw).hexdigest(),
                native_blocks=native_blocks,
                controls=self.controls,
                arm="fixed",
                max_capture_bytes=100,
                **self.bounds
            )

    def inspect_witness(self, trace, run, **overrides):
        ledger_bytes = json.dumps(trace).encode()
        raw = json.dumps(run).encode()
        args = dict(
            ledger_bytes=ledger_bytes,
            ledger_sha256=hashlib.sha256(ledger_bytes).hexdigest(),
            capture_bytes=raw,
            expected_sha256=hashlib.sha256(raw).hexdigest(),
            max_ledger_bytes=100000,
            native_blocks=native_blocks,
            controls=self.controls,
            arm="fixed",
            max_capture_bytes=100000,
            **self.bounds
        )
        args.update(overrides)
        return scan_diagnostic.inspect_witnessed(**args)

    def test_strict_witness_and_pinned_ledger(self):
        run = copy.deepcopy(self.run)
        trace = self.trace
        run["input_witness"] = dict(
            format="scan-input-v1",
            window_ns=trace["window_ns"],
            seed=trace["seed"],
            elements=trace["elements"],
            buffer_elements=trace["buffer_elements"],
            count=len(trace["offers"]),
            offers=[
                {key: row[key] for key in ("id", "offer_ns", "start_index")}
                for row in trace["offers"]
            ],
        )
        self.assertEqual(
            self.inspect_witness(trace, run)["input_binding"],
            "producer-parsed-input-v1",
        )
        changes = (
            lambda w: w.update(seed=w["seed"] + (1 << 24)),
            lambda w: w.update(window_ns=99),
            lambda w: w.update(count=True),
            lambda w: w["offers"][0].update(start_index=1),
            lambda w: w["offers"][0].update(offer_ns=True),
            lambda w: w["offers"].reverse(),
            lambda w: w.update(extra=1),
        )
        for change in changes:
            broken = copy.deepcopy(run)
            change(broken["input_witness"])
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect_witness(trace, broken)
        del run["input_witness"]
        with self.assertRaises(ValueError):
            self.inspect_witness(trace, run)
        with self.assertRaises(ValueError):
            self.inspect_witness(trace, self.run, ledger_sha256="0" * 64)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_SCAN_WITNESS_BINARY"),
        "candidate scan binary required",
    )
    def test_native_both_arms_and_legacy_schema(self):
        binary = os.environ["SCHED_FLOW_SCAN_WITNESS_BINARY"]
        baseline = os.environ["SCHED_FLOW_SCAN_BASELINE_BINARY"]
        cpu = min(os.sched_getaffinity(0))
        trace = scan.generate(
            count=3,
            spacing_ns=1000000,
            window_ns=20000000,
            elements=32,
            buffer_elements=65536,
        )
        script = scan.native_input(trace)

        def run(exe, arm, witnessed):
            args = [exe, str(cpu), "cold", "64"]
            if arm == "fixed":
                args.append("--fixed-admission")
            if witnessed:
                args.append("--input-witness")
            result = subprocess.run(
                args,
                input=script,
                text=True,
                capture_output=True,
                check=True,
                timeout=15,
            )
            return json.loads(result.stdout)

        for arm in ("fixed", "candidate"):
            old = run(baseline, arm, False)
            legacy = run(binary, arm, False)
            observed = run(binary, arm, True)
            self.assertNotIn("input_witness", old)
            self.assertNotIn("input_witness", legacy)
            self.assertEqual(set(old), set(legacy))
            self.assertEqual(set(observed) - {"input_witness"}, set(legacy))
            observed["llc"] = native_blocks.scan_placement(
                cpu, "fits-llc", 4 * trace["buffer_elements"]
            )
            self.controls = dict(
                cpu=cpu,
                defer_trace_drain=False,
                cache="cold",
                working_set="fits-llc",
                target_llc_bytes=observed["llc"]["bytes"],
                policy_evidence_version=1,
            )
            self.bounds = dict(
                ledger=scan_ledger,
                max_offers=3,
                max_window_ns=20000000,
                max_payload_bytes=1000000,
            )
            result = self.inspect_witness(trace, observed, arm=arm)
            self.assertEqual(result["input_binding"], "producer-parsed-input-v1")
