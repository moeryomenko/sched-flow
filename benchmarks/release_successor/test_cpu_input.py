import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

import cpu_input

BENCH = Path(__file__).resolve().parents[1]
DRIVER = BENCH / "cpu-workloads" / "cpu_workloads.py"
ADAPTER = runpy.run_path(str(DRIVER))
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks


def digest(data):
    return hashlib.sha256(data).hexdigest()


def inspect(ledger, capture, controls, requested=None):
    return cpu_input.inspect(
        ledger,
        digest(ledger),
        capture,
        digest(capture),
        adapter=ADAPTER,
        native_blocks=native_blocks,
        controls=controls,
        requested=requested or dict(mode="observe", prefetch="demand"),
        max_offers=512,
        max_elements=1 << 20,
        max_window_ns=250_000_000,
        max_capture_bytes=16 << 20,
        max_ledger_bytes=16 << 20,
    )


class CpuInputTests(unittest.TestCase):
    def test_bounds_and_pins_precede_parse(self):
        for data, pin in ((b"{}", "0" * 64), (b"x" * 11, digest(b"x" * 11))):
            with self.assertRaises(ValueError):
                cpu_input.inspect(
                    data,
                    pin,
                    b"{}",
                    digest(b"{}"),
                    adapter=ADAPTER,
                    native_blocks=native_blocks,
                    controls={},
                    requested={},
                    max_offers=2,
                    max_elements=2,
                    max_window_ns=1,
                    max_capture_bytes=10,
                    max_ledger_bytes=10,
                )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_CPU_INPUT_BINARY"), "requires native CPU binary"
    )
    def test_native_families_pins_and_tampering(self):
        binary = os.environ["SCHED_FLOW_CPU_INPUT_BINARY"]
        for family in ("chase", "mixed", "affine-chase"):
            with self.subTest(family=family):
                ledger = subprocess.run(
                    [sys.executable, str(DRIVER), "generate", "--workload", family],
                    capture_output=True,
                    check=True,
                ).stdout
                from tempfile import TemporaryDirectory

                with TemporaryDirectory() as directory:
                    path = Path(directory) / "ledger.json"
                    path.write_bytes(ledger)
                    base = [sys.executable, str(DRIVER), "replay", str(path), binary]
                    witnessed = subprocess.run(
                        base + ["--input-witness"], capture_output=True, check=True
                    ).stdout
                    legacy = subprocess.run(
                        base, capture_output=True, check=True
                    ).stdout
                    raw, old = json.loads(witnessed), json.loads(legacy)
                    self.assertNotIn("input_witness", old)
                    self.assertEqual(set(raw) - {"input_witness"}, set(old))
                    controls = dict(
                        cpu=raw["topology"]["foreground_cpu"],
                        producer_cpu=raw["topology"]["producer_cpu"],
                        cache=raw["modes"]["cache"],
                        working_set=raw["controls"]["size"],
                        pause_ns=0,
                    )
                    self.assertEqual(
                        inspect(ledger, witnessed, controls)["input_binding"],
                        "producer-parsed-input-v1",
                    )
                    if family == "affine-chase":
                        for prefetch in ("demand", "next"):
                            arm = subprocess.run(
                                base
                                + [
                                    "--input-witness",
                                    "--admission",
                                    "fixed",
                                    "--prefetch",
                                    prefetch,
                                ],
                                capture_output=True,
                                check=True,
                            ).stdout
                            report = inspect(
                                ledger,
                                arm,
                                controls,
                                dict(mode="fixed", prefetch=prefetch),
                            )
                            self.assertEqual(
                                report["policy"],
                                {"admission": "fixed", "prefetch": prefetch},
                            )
                    if os.environ.get("SCHED_FLOW_CPU_BASELINE_BINARY"):
                        old_base = base.copy()
                        old_base[-1] = os.environ["SCHED_FLOW_CPU_BASELINE_BINARY"]
                        baseline = json.loads(
                            subprocess.run(
                                old_base, capture_output=True, check=True
                            ).stdout
                        )
                        self.assertEqual(set(old), set(baseline))
                    mutations = (
                        lambda w: w.update(seed=w["seed"] + 1),
                        lambda w: w.update(hold_after=w["hold_after"] - 1),
                        lambda w: w.update(pause_ns=1),
                        lambda w: w["offers"].pop(),
                        lambda w: w["offers"][0]["positions"].__setitem__(
                            0, 0 if w["offers"][0]["positions"][0] else 1
                        ),
                        lambda w: w["offers"].reverse(),
                    )
                    for mutate in mutations:
                        broken = copy.deepcopy(raw)
                        mutate(broken["input_witness"])
                        with self.assertRaises(ValueError):
                            inspect(ledger, json.dumps(broken).encode(), controls)
                    with self.assertRaises(ValueError):
                        inspect(
                            ledger, witnessed, dict(controls, cpu=controls["cpu"] + 1)
                        )
                    with self.assertRaises(ValueError):
                        inspect(
                            ledger,
                            witnessed,
                            controls,
                            dict(mode="fixed", prefetch="demand"),
                        )
                    with self.assertRaises(ValueError):
                        inspect(ledger, legacy, controls)
                    for malformed in (b"[]", b"null"):
                        with self.assertRaises(ValueError):
                            inspect(ledger, malformed, controls)
                    with self.assertRaises(ValueError):
                        inspect(
                            ledger, b'{"input_witness":{},"input_witness":{}}', controls
                        )


if __name__ == "__main__":
    unittest.main()
