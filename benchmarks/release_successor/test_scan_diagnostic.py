import copy
import hashlib
import json
from pathlib import Path
import sys
import unittest

import scan_diagnostic

BENCH = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCH))
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks
import scan_ledger
import test_scan


class ScanDiagnosticTests(unittest.TestCase):
    def setUp(self):
        fixture = test_scan.NativeScorerTests()
        fixture.setUp()
        self.trace, self.run = fixture.trace, fixture.run_data
        self.run.update(cpu=2, deferred_trace_drain=False,
            cache_preparation=dict(mode="cold", prime_sum=0),
            llc=dict(bytes=4 * 1024 * 1024, level=3, line_bytes=64, shared_cpus=[2]),
            runtime_threads=3, runtime_backing_bytes=1000,
            policy=dict(setting="fixed", root_rate=[1000000] * 4,
                startup_root_credits=[514000000000, 257000000000, 64000000000, 64000000000]))
        self.controls = dict(cpu=2, defer_trace_drain=False, cache="cold",
            working_set="fits-llc", target_llc_bytes=4 * 1024 * 1024,
            policy_evidence_version=1)
        self.bounds = dict(ledger=scan_ledger, max_offers=3, max_window_ns=100,
                           max_payload_bytes=1000000)

    def project(self, trace):
        return scan_diagnostic.project(trace, **self.bounds)

    def inspect(self, run, **kwargs):
        raw = json.dumps(run, separators=(",", ":")).encode()
        return scan_diagnostic.inspect(self.trace, raw, hashlib.sha256(raw).hexdigest(),
            native_blocks=native_blocks, controls=self.controls, arm="fixed",
            max_capture_bytes=100000, **self.bounds, **kwargs)

    def test_projection_uses_effective_inputs_and_bounds(self):
        value = self.project(self.trace)
        equivalent = copy.deepcopy(self.trace)
        equivalent["seed"] += 1 << 24
        equivalent["offers"][0]["deadline_ns"] += 1
        self.assertEqual(value, self.project(equivalent))
        for change in (lambda t: t["offers"][0].update(start_index=1),
                       lambda t: t.update(seed=t["seed"] + 1),
                       lambda t: t["offers"][1].update(offer_ns=1)):
            trace = copy.deepcopy(self.trace)
            change(trace)
            if trace["offers"][1]["offer_ns"] == 1:
                trace["offers"][2]["offer_ns"] = 1
            self.assertNotEqual(value, self.project(trace))
        with self.assertRaises(ValueError):
            scan_diagnostic.project(self.trace, **dict(self.bounds, max_offers=2))
        with self.assertRaises(ValueError):
            scan_diagnostic.project(self.trace, **dict(self.bounds, max_payload_bytes=1))

    def test_frozen_scan_policy_and_geometry_audit(self):
        result = self.inspect(self.run)
        self.assertEqual(result["policy"]["admission"], "fixed")
        self.assertEqual(result["input_binding"], "unavailable")
        for change in (lambda r: r["policy"].update(setting="observe"),
                       lambda r: r["policy"].update(root_rate=None),
                       lambda r: r.update(cpu=3),
                       lambda r: r["work"].update(bytes_read_per_scan=1),
                       lambda r: r["llc"].update(bytes=128)):
            run = copy.deepcopy(self.run)
            change(run)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.inspect(run)
        observe = copy.deepcopy(self.run)
        observe["policy"].update(setting="observe", root_rate=None, startup_root_credits=[0] * 4)
        raw = json.dumps(observe).encode()
        result = scan_diagnostic.inspect(self.trace, raw, hashlib.sha256(raw).hexdigest(),
            native_blocks=native_blocks, controls=self.controls, arm="candidate",
            max_capture_bytes=100000, **self.bounds)
        self.assertEqual(result["policy"]["admission"], "observe")

    def test_rejects_bad_pin_and_duplicate_json(self):
        raw = b'{"x":1,"x":2}'
        with self.assertRaises(ValueError):
            scan_diagnostic.inspect(self.trace, raw, "0" * 64, native_blocks=native_blocks,
                controls=self.controls, arm="fixed", max_capture_bytes=100, **self.bounds)
        with self.assertRaises(ValueError):
            scan_diagnostic.inspect(self.trace, raw, hashlib.sha256(raw).hexdigest(),
                native_blocks=native_blocks, controls=self.controls, arm="fixed",
                max_capture_bytes=100, **self.bounds)
