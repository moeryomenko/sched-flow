import copy
import json
import os
import subprocess
import unittest

import file_retention
import test_file_input_witness as fixture


class FileRetentionTest(fixture.FileInputWitnessTest):
    def retention(self, trace, capture, arm="fixed", cpu=4, **options):
        ledger, raw = fixture.encoded(trace), fixture.encoded(capture)
        args = dict(
            max_ledger_bytes=100000,
            max_capture_bytes=1000000,
            max_offers=64,
            max_window_ns=5000000000,
            adapter=fixture.ADAPTER,
            native_blocks=fixture.native_blocks,
            cpu=cpu,
            arm=arm,
            cutoff_ns=trace["window_ns"],
        )
        args.update(options)
        return file_retention.inspect(
            ledger, fixture.pin(ledger), raw, fixture.pin(raw), **args
        )

    def test_missing_and_no_samples_are_unavailable(self):
        with self.assertRaises(ValueError):
            self.retention(self.trace, self.capture)
        self.capture["retention_witness"] = dict(
            format="file-retention-ceiling-v1",
            initial_before_ns=-3,
            initial_after_ns=-2,
            initial_bytes=0,
            final_before_ns=105,
            final_after_ns=106,
            final_bytes=0,
            samples=[],
        )
        self.assertIsNone(
            self.retention(self.trace, self.capture)["peak_retained_bytes"]
        )
        with self.assertRaises(ValueError):
            self.retention(self.trace, self.capture, cutoff_ns=99)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_FILE_WITNESS_BINARY"), "native FILE binary required"
    )
    def test_native_ceiling_both_arms_and_tamper(self):
        binary = os.environ["SCHED_FLOW_FILE_WITNESS_BINARY"]
        cpu = min(os.sched_getaffinity(0))
        trace = fixture.ADAPTER["generate"](
            "file",
            count=3,
            spacing_ns=1000000,
            window_ns=50000000,
            deadline_ns=15000000,
        )
        wire = fixture.ADAPTER["native_input"](trace)
        for arm in ("fixed", "wait-for-offer"):
            raw = subprocess.run(
                [binary, "file", arm, str(cpu), "--retention-witness"],
                input=wire,
                text=True,
                capture_output=True,
                check=True,
                timeout=15,
            ).stdout
            capture = json.loads(raw)
            result = self.retention(trace, capture, arm, cpu)
            self.assertEqual(result["peak_retained_bytes"], 8192)
            broken = copy.deepcopy(capture)
            broken["retention_witness"]["samples"][0]["after_ns"] = trace["window_ns"]
            with self.assertRaises(ValueError):
                self.retention(trace, broken, arm, cpu)
            broken = copy.deepcopy(capture)
            broken["retention_witness"]["initial_after_ns"] = 1
            self.assertIsNone(
                self.retention(trace, broken, arm, cpu)["peak_retained_bytes"]
            )
