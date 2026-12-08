import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from counter_pair import (
    capture,
    evaluate,
    file_digest,
    validate_capture,
    validate_design,
)


class CounterPairTest(unittest.TestCase):
    def setUp(self):
        self.design = {
            "schema_version": 1,
            "cpus": [2, 6],
            "fixed": "counter-packed",
            "candidate": "counter-padded",
            "updates_per_worker": 100,
            "repetitions": 8,
        }
        self.fixed = {
            "schema_version": 1,
            "benchmark": "atomic-counter",
            "workers": 2,
            "layout": "counter-packed",
            "completed": 200,
            "wall_ns": 2000,
            "process_cpu_ns": 3000,
            "cache_line_bytes": 64,
            "counter_stride_bytes": 8,
            "thread_placement": [
                {
                    "initial_cpu": cpu,
                    "final_cpu": cpu,
                    "observed_migrations": 0,
                    "affinity_verified": True,
                }
                for cpu in self.design["cpus"]
            ],
        }
        self.candidate = self.fixed | {
            "layout": "counter-padded",
            "counter_stride_bytes": 64,
            "wall_ns": 1000,
        }

    def test_receipts_require_matching_placement_layout_and_completed_work(self):
        validate_design(self.design, {2, 3, 6})
        validate_capture(self.fixed, self.design, self.design["fixed"])
        validate_capture(self.candidate, self.design, self.design["candidate"])
        for bad in (
            self.candidate
            | {"thread_placement": self.candidate["thread_placement"][::-1]},
            self.candidate | {"counter_stride_bytes": 8},
            self.candidate | {"completed": 199},
        ):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                validate_capture(bad, self.design, self.design["candidate"])
        with self.assertRaisesRegex(ValueError, "distinct permitted"):
            validate_design(self.design | {"cpus": [2, 2]}, {2, 3, 6})

    def test_process_cpu_cost_can_fail_despite_throughput_gain(self):
        self.assertEqual(evaluate([(self.fixed, self.candidate)] * 8)["status"], "PASS")
        slower = self.candidate | {"process_cpu_ns": 6000}
        report = evaluate([(self.fixed, slower)] * 8)
        self.assertEqual(report["status"], "FAIL")
        self.assertEqual(report["comparisons"]["update_throughput"]["status"], "pass")
        self.assertEqual(
            report["comparisons"]["process_cpu_per_update"]["status"], "fail"
        )

    def test_operation_state_checks_slot_identity_and_private_retirement(self):
        design = self.design | {
            "benchmark": "static-operation-state",
            "fixed": 1,
            "candidate": 2,
            "operations_per_worker": 100,
        }
        validate_design(design, {2, 6})
        fixed = self.fixed | {
            "benchmark": design["benchmark"],
            "slots": 1,
            "backing_bytes_per_slot": 64,
            "busy_by_worker": [16, 8],
        }
        candidate = fixed | {"slots": 2, "busy_by_worker": [0, 0], "wall_ns": 1000}
        validate_capture(fixed, design, 1)
        validate_capture(candidate, design, 2)
        with self.assertRaisesRegex(ValueError, "reservation accounting"):
            validate_capture(candidate | {"busy_by_worker": [1, 0]}, design, 2)
        with self.assertRaisesRegex(ValueError, "geometry changed"):
            evaluate(
                [(fixed, candidate | {"backing_bytes_per_slot": 128})],
                benchmark=design["benchmark"],
            )
        report = evaluate([(fixed, candidate)] * 8, benchmark=design["benchmark"])
        self.assertEqual(report["status"], "PASS")
        self.assertEqual(report["comparisons"]["operation_throughput"]["median"], 2)

    def test_diagnostic_keeps_whole_command_counter_scope(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binary, profiler = root / "benchmark", root / "profiler"
            binary.write_bytes(b"fixture")
            profiler.write_bytes(b"profiler fixture")
            args = SimpleNamespace(
                binary=binary,
                out=root,
                profiler=profiler,
                profiler_sha256=file_digest(profiler),
            )
            design = self.design | {"binary_sha256": file_digest(binary)}
            evidence = {"environment": {}, "captures": []}

            def launch(argv, stdout, stderr, timeout):
                self.assertEqual(argv[:2], [str(profiler), "--output"])
                self.assertEqual(argv[3:5], ["--", str(binary)])
                stdout.write_text(json.dumps(self.fixed))
                stderr.touch()
                Path(argv[2]).write_text(
                    json.dumps(
                        {
                            "schema_version": 1,
                            "scope": "command-and-inherited-tasks",
                            "wall_ns": 2000,
                            "workload_exit": 0,
                            "counters": [
                                {
                                    "event": "cycles",
                                    "unit": "count",
                                    "reading": [4000, 100, 50],
                                }
                            ],
                        }
                    )
                )
                return 0

            with (
                patch("counter_pair.stable_environment", return_value={}),
                patch("counter_pair.launch", side_effect=launch),
            ):
                capture(
                    args, design, "fixed", "diagnostic-fixed", evidence, diagnostic=True
                )
            captured = evidence["captures"][0]
            self.assertEqual(captured["status"], "PASS")
            self.assertEqual(
                captured["hardware_counters"]["scope"], "command-and-inherited-tasks"
            )
            self.assertEqual(
                captured["hardware_counters"]["counters"][0]["per_useful_operation"], 40
            )
            self.assertEqual(
                captured["counter_artifact"]["sha256"],
                file_digest(root / "diagnostic-fixed.counters.json"),
            )
