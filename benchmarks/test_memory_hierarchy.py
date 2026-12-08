import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from memory_sweep import ARRAYS, CHAINS, MODES, chase_access_budget, matrix
from memory_sweep_run import (
    paired_results,
    recording_receipt,
    valid_case,
    validate_capture,
    validate_peer,
)
from profiling import parse_native_capture


BINARY = os.environ.get("SCHED_FLOW_MEMORY_HIERARCHY_BINARY")


class MatrixTest(unittest.TestCase):
    def test_prefetch_receipt_has_to_match_planned_distance(self):
        case = {
            "kernel": "chase",
            "bytes": 4096,
            "seed": 11,
            "rounds": 257,
            "chains": 4,
            "cpu": 7,
            "prefetch": "lookahead",
            "prefetch_distance": 2,
        }
        receipt = {
            "schema_version": 1,
            "mode": "chase",
            "data_bytes": 4096,
            "timed_footprint_bytes": 4096,
            "seed": 11,
            "rounds": 257,
            "chains": 4,
            "completed_access_units": 1028,
            "placement": {
                "affinity_verified": True,
                "initial_cpu": 7,
                "final_cpu": 7,
                "observed_migrations": 0,
            },
            "wall_ns": 10,
            "thread_cpu_ns": 10,
            "minor_faults": 0,
            "major_faults": 0,
            "checksum": 41,
            "prefetch": "lookahead",
            "prefetch_distance": 2,
        }
        validate_capture(case, receipt)
        with self.assertRaisesRegex(ValueError, "planned prefetch_distance"):
            validate_capture(case, receipt | {"prefetch_distance": 1})
        with self.assertRaisesRegex(ValueError, "unplanned prefetch"):
            validate_capture(
                {
                    key: value
                    for key, value in case.items()
                    if not key.startswith("prefetch")
                },
                receipt,
            )

    def test_prefetch_plan_preserves_chase_geometry(self):
        hardware = {"topology": [{"cpu": 7, "caches": {"status": "unavailable"}}]}
        baseline = matrix(hardware, 7, 65536, 11)
        plan = matrix(hardware, 7, 65536, 11, include_prefetch=True)
        profiles = [case for case in plan["cases"] if "prefetch" in case]
        self.assertGreater(len(profiles), 0)
        for case in profiles:
            self.assertTrue(valid_case(case, [7]))
            demand = {
                key: value
                for key, value in case.items()
                if not key.startswith("prefetch")
            }
            self.assertIn(demand, baseline["cases"])
            if case["prefetch"] == "lookahead":
                self.assertFalse(
                    valid_case(case | {"prefetch_distance": case["chains"]}, [7])
                )

    def test_matrix_respects_effective_topology_and_timed_footprint(self):
        present = lambda value: {"status": "available", "value": value}
        cache = {
            "bytes": present(32768),
            "type": present("Data"),
        }
        hardware = {"topology": [{"cpu": 7, "caches": present([cache])}]}
        plan = matrix(hardware, 7, 65536, 11)
        self.assertEqual(matrix(hardware, 7, 65536, 11), plan)
        self.assertEqual(plan["cache_boundaries_bytes"], [32768])
        self.assertEqual(plan["status"], "NOT_RUN")
        with self.assertRaises(ValueError):
            matrix(hardware, 0, 65536, 11)
        for case in plan["cases"]:
            self.assertTrue(valid_case(case, [7]))
            self.assertFalse(valid_case(case | {"cpu": 9}, [7]))
            self.assertLessEqual(case["bytes"] * ARRAYS.get(case["kernel"], 1), 65536)
            if case["kernel"] == "chase":
                self.assertEqual(
                    case["rounds"] * case["chains"], chase_access_budget(case["bytes"])
                )

    def test_large_footprint_budget_covers_final_gap_in_cycle(self):
        size = 128 * 1024**2 + 20
        elements = size // 4
        for chains in CHAINS:
            rounds = chase_access_budget(size) // chains
            final_gap = elements - (chains - 1) * elements // chains
            self.assertGreaterEqual(rounds, final_gap)
            self.assertNotEqual(rounds % elements, 0)

    def test_paired_results_use_process_pairs_and_keep_missing_pairs(self):
        attempts = [
            {
                "case_index": index,
                "repetition": repeat,
                "status": "PASS",
                "access_units": 100,
                "wall_ns": 200 if index == 0 else 100,
            }
            for repeat in range(8)
            for index in (0, 5)
        ]
        result = paired_results(attempts, [0, 5], 8)
        self.assertEqual(result["status"], "PASS")
        self.assertEqual(result["interval"], [2, 2])
        self.assertEqual(result["observed_pairs"], 8)
        incomplete = paired_results(attempts[:-1], [0, 5], 8)
        self.assertEqual(incomplete["status"], "INCONCLUSIVE")
        self.assertEqual(incomplete["observed_pairs"], 7)

    def test_partial_recording_keeps_per_event_open_error(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "perf.data"
            stderr = Path(directory) / "stderr"
            path.write_bytes(b"fixture")
            stderr.write_text(
                "The sys_perf_event_open() syscall failed for event (ibs_op//u): Invalid argument"
            )
            with patch("memory_sweep_run.recorded_events", return_value={"cycles:u"}):
                result = recording_receipt(["ibs_op//", "cycles:u"], [7], path, stderr)
        self.assertEqual(result["status"], "partial")
        self.assertEqual(result["scope"], "system-wide-selected-cpus")
        self.assertEqual(
            result["event_outcomes"][0]["reason"], "event-open-invalid-argument"
        )
        self.assertEqual(result["event_outcomes"][1]["status"], "available")


@unittest.skipUnless(BINARY, "set SCHED_FLOW_MEMORY_HIERARCHY_BINARY for native checks")
class NativeMemoryTest(unittest.TestCase):
    def run_kernel(
        self, mode, rounds=1, chains=1, *, phase_counters=False, peer=None, prefetch=()
    ):
        cpu = min(os.sched_getaffinity(0))
        result = subprocess.run(
            [
                BINARY,
                mode,
                "16384",
                "29",
                str(rounds),
                str(chains),
                str(cpu),
                *(["--phase-counters"] if phase_counters else []),
                *(["--peer-cpu", str(peer)] if peer is not None else []),
                *prefetch,
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        row = json.loads(result.stdout)
        self.assertTrue(row["placement"]["affinity_verified"])
        self.assertEqual(row["placement"]["final_cpu"], cpu)
        return row

    def test_access_modes_verify_data(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                result = self.run_kernel(mode)
                self.assertEqual(result["completed_access_units"], 4096)
                self.assertNotIn("phase_counters", result)
                self.assertEqual(
                    result["timed_footprint_bytes"], 16384 * ARRAYS.get(mode, 1)
                )
                case = {
                    "kernel": mode,
                    "bytes": 16384,
                    "seed": 29,
                    "rounds": 1,
                    "chains": 1,
                    "cpu": min(os.sched_getaffinity(0)),
                }
                validate_capture(case, result)
                with self.assertRaisesRegex(ValueError, "completed_access_units"):
                    validate_capture(case, result | {"completed_access_units": 0})

    def test_prefetch_profiles_preserve_all_chase_endpoints(self):
        plain = self.run_kernel("chase", 1031, 4)
        for flags, kind, distance in (
            (("--prefetch-next",), "next", 0),
            (("--prefetch-distance", "1"), "lookahead", 1),
            (("--prefetch-distance", "3"), "lookahead", 3),
        ):
            with self.subTest(flags=flags):
                result = self.run_kernel("chase", 1031, 4, prefetch=flags)
                self.assertEqual(result["checksum"], plain["checksum"])
                self.assertEqual(
                    result["completed_access_units"], plain["completed_access_units"]
                )
                self.assertEqual(result["prefetch"], kind)
                self.assertEqual(result["prefetch_distance"], distance)

    def test_phase_counters_keep_scope_and_completed_access_units(self):
        capture = self.run_kernel("chase", 8193, phase_counters=True)
        raw = capture["phase_counters"]
        useful = capture["completed_access_units"]
        self.assertEqual(raw["wall_ns"], capture["wall_ns"])
        self.assertEqual(parse_native_capture(raw)["status"], "invalid")
        counters = parse_native_capture(raw, scope="kernel-thread", useful_work=useful)
        self.assertIn(counters["status"], ("available", "unavailable"))
        self.assertEqual(len(counters["counters"]), 12)
        for event in counters["counters"]:
            if event["status"] == "available":
                self.assertAlmostEqual(
                    event["per_useful_operation"], event["scaled"] / useful
                )
            else:
                self.assertIn("reason", event)
                self.assertNotIn("per_useful_operation", event)

    def test_interfering_workers_overlap_and_have_distinct_placement(self):
        cpus = sorted(os.sched_getaffinity(0))
        if len(cpus) < 2:
            self.skipTest("two permitted CPUs required")
        rounds = 1_000_003
        capture = self.run_kernel("chase", rounds, peer=cpus[1])
        case = {
            "kernel": "chase",
            "bytes": 16384,
            "seed": 29,
            "rounds": rounds,
            "chains": 1,
            "cpu": cpus[0],
        }
        self.assertGreater(validate_peer(case, capture, cpus[1]), 0)
        with self.assertRaisesRegex(ValueError, "overlap"):
            validate_peer(case, capture | {"overlap_ns": 0}, cpus[1])

    def test_unavailable_peer_does_not_leave_primary_at_barrier(self):
        allowed = os.sched_getaffinity(0)
        unavailable = next((cpu for cpu in range(1024) if cpu not in allowed), None)
        if unavailable is None:
            self.skipTest("no unavailable CPU to test")
        result = subprocess.run(
            [
                BINARY,
                "chase",
                "16384",
                "29",
                "8193",
                "1",
                str(min(allowed)),
                "--peer-cpu",
                str(unavailable),
            ],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 2, result.stderr)

    def test_all_chain_counts_are_deterministic(self):
        for chains in CHAINS:
            with self.subTest(chains=chains):
                first = self.run_kernel("chase", 8193, chains)
                second = self.run_kernel("chase", 8193, chains)
                self.assertEqual(first["checksum"], second["checksum"])
                self.assertEqual(first["completed_access_units"], 8193 * chains)
