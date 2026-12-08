"""Integration checks for optional producer timing capture."""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

DRIVER = Path(__file__).parent / "cpu-workloads" / "cpu_workloads.py"
BINARY = os.environ.get("SCHED_FLOW_CPU_WORKLOADS_BINARY")


def command(*args, diagnostic=False, pacing=None, spin_ns=None, cpu_sample=False):
    env = os.environ.copy()
    env.pop("SCHED_FLOW_PRODUCER_DIAG", None)
    if diagnostic:
        env["SCHED_FLOW_PRODUCER_DIAG"] = "1"
    if cpu_sample:
        env["SCHED_FLOW_PRODUCER_CPU_SAMPLE"] = "1"
    if pacing:
        env["SCHED_FLOW_PRODUCER_PACING"] = pacing
    if spin_ns is not None:
        env["SCHED_FLOW_PRODUCER_SPIN_NS"] = str(spin_ns)
    return subprocess.run(
        [sys.executable, "-B", str(DRIVER), *map(str, args)],
        capture_output=True,
        text=True,
        timeout=30,
        env=env,
    )


@unittest.skipUnless(BINARY, "set SCHED_FLOW_CPU_WORKLOADS_BINARY")
class ProducerDiagnosticTest(unittest.TestCase):
    def test_expired_window_records_cutoff_without_attempt(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.json"
            generated = command(
                "generate", "--workload", "chase", "--count", 1, "--window-ns", 1
            )
            self.assertEqual(generated.returncode, 0, generated.stderr)
            path.write_text(generated.stdout)
            run = command("replay", path, BINARY, diagnostic=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            records = [line.split(",") for line in run.stderr.splitlines()]
            self.assertEqual(records[0][16], "1")
            rows = [line for line in records if line[0] == "producer_diag_row"]
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0][16], "0")
            self.assertGreaterEqual(int(rows[0][11]), 1)
            result = json.loads(run.stdout)
            self.assertEqual(result["runtime_counts"]["offered"], 0)
            self.assertFalse(result["capture_gate_pass"])
            overdue = command(
                "replay",
                path,
                BINARY,
                diagnostic=True,
                pacing="hybrid",
                spin_ns=200_000,
            )
            self.assertEqual(overdue.returncode, 0, overdue.stderr)
            row = next(
                line.split(",")
                for line in overdue.stderr.splitlines()
                if line.startswith("producer_diag_row,")
            )
            self.assertEqual(row[16], "0")
            self.assertGreaterEqual(int(row[18]), int(row[17]))

    def test_planned_offers_and_attempts_are_preserved(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.json"
            generated = command("generate", "--workload", "mixed")
            self.assertEqual(generated.returncode, 0, generated.stderr)
            path.write_text(generated.stdout)
            fixture = json.loads(generated.stdout)
            off = command("replay", path, BINARY, "--hold-after", 4)
            on = command("replay", path, BINARY, "--hold-after", 4, diagnostic=True)
            self.assertEqual(off.returncode, 0, off.stderr)
            self.assertEqual(on.returncode, 0, on.stderr)
            self.assertEqual(off.stderr, "")
            self.assertEqual(set(json.loads(off.stdout)), set(json.loads(on.stdout)))
            events = json.loads(on.stdout)["events"]
            lines = [line.split(",") for line in on.stderr.splitlines()]
            self.assertEqual(lines[0][16], "1")
            rows = [line for line in lines if line[0] == "producer_diag_row"]
            offers = [line for line in lines if line[0] == "producer_diag_offer"]
            self.assertEqual([int(row[1]) for row in rows], list(range(4)))
            self.assertEqual(
                [(int(row[1]), int(row[2])) for row in offers],
                [(item["id"], item["offer_ns"]) for item in fixture["offers"]],
            )
            self.assertEqual([int(row[3]) for row in offers], [1] * 4 + [0] * 4)
            self.assertEqual([int(row[16]) for row in rows], [1] * 4)
            for row, event in zip(rows, events):
                times = list(map(int, row[3:]))
                self.assertLessEqual(times[0], times[1])  # prepare
                self.assertLessEqual(times[1], times[2])  # clock bracket
                self.assertLessEqual(times[2], times[4])
                self.assertLessEqual(times[6], times[7])  # wait and submit
                self.assertEqual(times[8], event["submit_ns"])
                self.assertLessEqual(times[9], times[10])  # submit and entry
                self.assertLessEqual(times[10], times[11])  # call
                self.assertLessEqual(times[11], times[12])  # bookkeeping

    def test_cpu_sample_is_opt_in_and_does_not_change_stdout_schema(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.json"
            generated = command("generate", "--workload", "chase", "--count", 2)
            self.assertEqual(generated.returncode, 0, generated.stderr)
            path.write_text(generated.stdout)
            normal = command("replay", path, BINARY)
            sampled = command("replay", path, BINARY, cpu_sample=True)
            self.assertEqual(normal.returncode, 0, normal.stderr)
            self.assertEqual(sampled.returncode, 0, sampled.stderr)
            self.assertEqual(
                set(json.loads(normal.stdout)), set(json.loads(sampled.stdout))
            )
            records = [line.split(",") for line in sampled.stderr.splitlines()]
            cpu = next(row for row in records if row[0] == "producer_diag_cpu_sample")
            self.assertEqual(len(cpu), 3)
            self.assertGreaterEqual(int(cpu[2]), int(cpu[1]))
            self.assertTrue(
                any(row[0] == "producer_diag_context_switches" for row in records)
            )

    def test_pacing_arms_and_hybrid_validation(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.json"
            generated = command(
                "generate",
                "--workload",
                "mixed",
                "--count",
                4,
                "--spacing-ns",
                8_000_000,
                "--window-ns",
                40_000_000,
            )
            self.assertEqual(generated.returncode, 0, generated.stderr)
            path.write_text(generated.stdout)
            variants = (
                ("clock-nanosleep", None),
                ("hybrid", 5_000),
                ("hybrid", 200_000),
                ("spin-only", None),
            )
            for arm, window in variants:
                result = command(
                    "replay", path, BINARY, diagnostic=True, pacing=arm, spin_ns=window
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                meta = next(
                    line.split(",")
                    for line in result.stderr.splitlines()
                    if line.startswith("producer_diag_meta,")
                )
                self.assertEqual(meta[17], arm)
                self.assertEqual(int(meta[18]), window or 0)
                rows = [
                    line.split(",")
                    for line in result.stderr.splitlines()
                    if line.startswith("producer_diag_row,")
                ]
                self.assertEqual(len(rows), 4)
                if arm in ("hybrid", "spin-only"):
                    for row in rows:
                        self.assertGreaterEqual(int(row[17]), 0)
                        self.assertGreaterEqual(int(row[18]), int(row[17]))
            invalid = command(
                "replay", path, BINARY, diagnostic=True, pacing="hybrid", spin_ns=7_000
            )
            self.assertNotEqual(invalid.returncode, 0)
            self.assertIn("unsupported hybrid spin window", invalid.stderr)
