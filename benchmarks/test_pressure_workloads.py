import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest


RUNNER = Path(__file__).parent / "pressure-workloads" / "workloads.py"


def command(*args, check=True):
    result = subprocess.run(
        [sys.executable, "-B", str(RUNNER), *map(str, args)],
        capture_output=True,
        text=True,
        timeout=20,
    )
    if check and result.returncode:
        raise AssertionError(result.stderr)
    return result


class PressureLedgerTests(unittest.TestCase):
    def test_seed_controls_repeatable_storm_with_every_phase(self):
        first = command("generate", "cancel", "--seed", 2021).stdout
        self.assertEqual(first, command("generate", "cancel", "--seed", 2021).stdout)
        self.assertNotEqual(first, command("generate", "cancel", "--seed", 2022).stdout)
        rows = json.loads(first)["offers"]
        phases = {row["target_phase"] for row in rows if row["kind"] == "target"}
        self.assertEqual(phases, {"idle", "queued", "committed"})
        self.assertEqual([row["id"] for row in rows], list(range(len(rows))))
        self.assertEqual(
            sorted(row["offer_ns"] for row in rows), [row["offer_ns"] for row in rows]
        )

    def test_tampered_ledger_and_excessive_cutoff_fail_before_replay(self):
        trace = json.loads(command("generate", "cancel").stdout)
        trace["offers"].append(trace["offers"][0])
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "trace.json"
            path.write_text(json.dumps(trace))
            result = command("replay", path, "/nonexistent", "--cpu", 0, check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid development ledger", result.stderr)
        self.assertNotEqual(
            command(
                "generate", "cancel", "--cutoff-ns", 6_000_000_000, check=False
            ).returncode,
            0,
        )

    def test_missing_and_duplicate_dispositions_fail_reconciliation(self):
        helper = runpy.run_path(str(RUNNER))
        trace = helper["generate"]("cancel", 2021, 1, None, False, False)
        events = [dict(id=row["id"], status="unsubmitted") for row in trace["offers"]]
        self.assertEqual(
            helper["reconcile"](trace, {"events": events})["unsubmitted"], len(events)
        )
        with self.assertRaisesRegex(ValueError, "lost or extra"):
            helper["reconcile"](trace, {"events": events[:-1]})
        events[1] = events[0]
        with self.assertRaisesRegex(ValueError, "duplicate or misordered"):
            helper["reconcile"](trace, {"events": events})


@unittest.skipUnless(
    os.environ.get("SCHED_FLOW_PRESSURE_BINARY"),
    "set SCHED_FLOW_PRESSURE_BINARY for the installed consumer",
)
class InstalledPressureTests(unittest.TestCase):
    def replay(self, mode, *options):
        trace = command("generate", mode, *options).stdout
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "trace.json"
            path.write_text(trace)
            return json.loads(
                command(
                    "replay",
                    path,
                    os.environ["SCHED_FLOW_PRESSURE_BINARY"],
                    "--cpu",
                    min(os.sched_getaffinity(0)),
                ).stdout
            )

    def test_storm_checks_actual_phases_and_reports_cutoff(self):
        run = self.replay("cancel")
        self.assertEqual(run["phase_counts"], {"idle": 3, "queued": 3, "committed": 3})
        self.assertGreater(run["runtime_counts"]["rejected"], 0)
        self.assertEqual(run["lost_records"], 0)
        cut = self.replay("cancel", "--cutoff-ns", 1)
        self.assertEqual(cut["summary"]["unsubmitted"], cut["summary"]["offered"])
        cut = self.replay("cancel", "--cutoff-ns", 6_000_000)
        self.assertEqual(cut["summary"]["unfinished"], 1)
        self.assertEqual(cut["summary"]["oldest_unfinished_age_ns"], 5_000_000)
        self.assertGreater(cut["stops"][0]["stop_ns"], 6_000_000)
        self.assertEqual(cut["runtime_counts"]["delivered"], 1)

    def test_memory_ramp_caps_charge_and_returns_mappings(self):
        run = self.replay("memory")
        self.assertEqual(run["peak_retained_bytes"], run["retention_cap_bytes"])
        self.assertGreater(run["capacity_rejections"], 0)
        self.assertEqual(run["samples"][-1]["retained_bytes"], 0)
        self.assertEqual(run["samples"][-1]["mapped_bytes"], 0)
        off = self.replay("memory", "--no-observers")
        self.assertIsNone(off["samples"][0]["resident_bytes"])
        self.assertIsNone(off["samples"][0]["cache_misses"])

    def test_successor_memory_wire_and_invalid_permutations(self):
        helper = runpy.run_path(
            str(Path(__file__).parent / "release_successor" / "memory_input.py")
        )
        trace = helper["make_input"]("nominal", 54_000_000, False, 17)
        wire = helper["wire"](trace)
        binary = os.environ["SCHED_FLOW_PRESSURE_BINARY"]
        cpu = str(min(os.sched_getaffinity(0)))

        def run(data):
            return subprocess.run(
                [binary, cpu], input=data, capture_output=True, text=True, timeout=12
            )

        rows = wire.splitlines()
        for index, replacement in ((2, rows[1].split()[3]), (9, rows[8].split()[3])):
            broken = rows.copy()
            row = broken[index].split()
            row[3] = replacement
            broken[index] = " ".join(row)
            result = run("\n".join(broken) + "\n")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("invalid pressure offer row bounds", result.stderr)
        for bad_wire in (
            wire.replace("memory-successor-v1", "memory", 1),
            wire.replace("memory-successor-v1", "memory-successor-v2", 1),
            wire + "extra\n",
        ):
            self.assertNotEqual(run(bad_wire).returncode, 0)
        result = run(wire)
        self.assertEqual(result.returncode, 0, result.stderr)
        jitter = helper["make_input"]("nominal", 54_000_000, False, 40320)
        jitter_wire = helper["wire"](jitter)
        for load, spacing in (
            ("nominal", 3_000_000),
            ("near-knee", 1_500_000),
            ("overload", 750_000),
        ):
            candidate = helper["make_input"](
                load, 18 * spacing, False, helper["CAPACITY"] - 1
            )
            parsed = subprocess.run(
                [binary, cpu, "invalid-policy"],
                input=helper["wire"](candidate),
                capture_output=True,
                text=True,
                timeout=12,
            )
            self.assertIn("invalid pressure workload policy", parsed.stderr)
        jitter_result = run(jitter_wire)
        self.assertEqual(jitter_result.returncode, 0, jitter_result.stderr)
        broken = jitter_wire.splitlines()
        row = broken[3].split()
        row[1] = "6000001"
        broken[3] = " ".join(row)
        self.assertIn(
            "invalid pressure offer row bounds", run("\n".join(broken) + "\n").stderr
        )
        broken = jitter_wire.splitlines()
        header = broken[0].split()
        header[1] = str(17 * 3_000_000 + 7 * (3_000_000 // 32))
        broken[0] = " ".join(header)
        self.assertIn("cutoff or seal", run("\n".join(broken) + "\n").stderr)
        capture = json.loads(result.stdout)
        self.assertEqual(capture["workload"], "memory")
        self.assertGreater(capture["capacity_rejections"], 0)
        self.assertEqual(capture["samples"][-1]["mapped_bytes"], 0)

    def test_successor_shutdown_wire_parser(self):
        helper = runpy.run_path(
            str(Path(__file__).parent / "release_successor" / "shutdown_input.py")
        )
        trace = helper["make_input"]("nominal", 72_000_000, 7, False, 1)
        wire = helper["wire"](trace)
        binary = os.environ["SCHED_FLOW_PRESSURE_BINARY"]
        cpu = str(min(os.sched_getaffinity(0)))

        def parse(data):
            return subprocess.run(
                [binary, cpu, "invalid-policy"],
                input=data,
                capture_output=True,
                text=True,
                timeout=12,
            ).stderr

        self.assertIn("invalid pressure workload policy", parse(wire))
        for load, spacing in (
            ("nominal", 3_000_000),
            ("near-knee", 1_500_000),
            ("overload", 750_000),
        ):
            for seal in (4, 7, 10):
                candidate = helper["make_input"](
                    load, 24 * spacing, seal, False, helper["RANK_CAPACITY"] - 1
                )
                self.assertIn(
                    "invalid pressure workload policy", parse(helper["wire"](candidate))
                )
        rows = wire.splitlines()
        for index, value in ((3, 6_000_001), (8, 21_093_750)):
            broken = rows.copy()
            row = broken[index].split()
            row[1] = str(value)
            broken[index] = " ".join(row)
            self.assertIn(
                "invalid pressure offer row bounds", parse("\n".join(broken) + "\n")
            )
        header = rows[0].split()
        header[1] = str(23 * 3_000_000 + 7 * (3_000_000 // 32))
        self.assertIn(
            "cutoff or seal",
            parse(" ".join(header) + "\n" + "\n".join(rows[1:]) + "\n"),
        )
        self.assertIn(
            "invalid pressure offer row bounds",
            parse(wire.replace("shutdown-successor-v1", "shutdown", 1)),
        )
        self.assertIn(
            "pressure header",
            parse(wire.replace("shutdown-successor-v1", "shutdown-successor-v2", 1)),
        )
        self.assertIn("extra pressure input", parse(wire + "extra\n"))
        legacy = runpy.run_path(str(RUNNER))
        legacy_trace = legacy["generate"](
            "shutdown", 2021, 72_000_000, 21_000_000, False, False
        )
        self.assertIn(
            "invalid pressure workload policy",
            parse(legacy["native_input"](legacy_trace)),
        )

    def test_shutdown_continues_offers_and_recovers_timeout(self):
        for offset in (12_000_000, 21_000_000, 30_000_000):
            run = self.replay("shutdown", "--seal-ns", offset)
            self.assertFalse(run["timed_out"])
            self.assertGreater(run["pre_seal_rejected"], 0)
            self.assertGreater(run["post_seal_rejected"], 0)
            self.assertGreater(run["reclamation"]["bytes_after_join"], 0)
            self.assertEqual(run["reclamation"]["bytes_after_reclaim"], 0)
        run = self.replay("shutdown", "--timeout-control")
        self.assertTrue(run["timed_out"])
        self.assertFalse(run["timeout"]["execution_quiescent"])
        self.assertTrue(run["timeout"]["managed_slot_occupied"])
        self.assertGreater(run["timeout"]["unfinished_age_ns"], 0)
        self.assertLess(run["quiescent_ns"], run["joined_ns"])
        self.assertLess(run["joined_ns"], run["reclaimed_ns"])
