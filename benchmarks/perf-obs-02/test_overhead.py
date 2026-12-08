import importlib.util
import io
import json
import tempfile
import unittest
from collections import Counter
from contextlib import redirect_stdout
from pathlib import Path
from types import SimpleNamespace
from unittest import mock


SPEC = importlib.util.spec_from_file_location(
    "overhead", Path(__file__).with_name("overhead.py")
)
overhead = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(overhead)


class OverheadProtocolTest(unittest.TestCase):
    def test_plan_is_fixed_balanced_and_separates_cohorts(self):
        plan = overhead.make_plan(20261208)
        self.assertEqual(len(plan), 80)
        self.assertEqual(plan, overhead.make_plan(20261208))
        self.assertNotEqual(plan, overhead.make_plan(20261209))
        for route in ("ts-managed", "ves-registered"):
            for contrast in ("compiled-hooks", "active-observer"):
                for cohort, size in (("exploratory", 4), ("heldout", 16)):
                    pairs = [
                        p
                        for p in plan
                        if (p["route"], p["contrast"], p["cohort"])
                        == (route, contrast, cohort)
                    ]
                    self.assertEqual(len(pairs), size)
                    self.assertEqual(
                        Counter(p["order"] for p in pairs),
                        {"AB": size // 2, "BA": size // 2},
                    )
        self.assertEqual([p["cohort"] for p in plan[:16]], ["exploratory"] * 16)
        self.assertEqual([p["cohort"] for p in plan[16:]], ["heldout"] * 64)

    def test_cgroup_controls_prove_inheritance_or_reject_unknown(self):
        missing = {"status": "UNSUPPORTED", "reason": "not present", "errno": 2}
        root = {
            "path": "/cg",
            "cgroup.subtree_control": "cpu memory",
            "cgroup.controllers": "cpu memory cpuset",
            "mount_id": 7,
            "device": 9,
            "cpuset.cpus.effective": "0-15",
        }
        parent = {
            "path": "/cg/parent",
            "cgroup.subtree_control": "cpu memory",
            "cgroup.controllers": "cpu memory",
            "mount_id": 7,
            "device": 9,
            "cpu.max": "max 100000",
            "cpu.max.burst": "0",
            "cpu.weight": "100",
            "memory.max": "max",
            "memory.high": "max",
            "cpuset.cpus.effective": missing,
        }
        leaf = {
            "path": "/cg/parent/leaf",
            "cgroup.subtree_control": "",
            "mount_id": 7,
            "device": 9,
            "cpu.max": "100000 100000",
            "cpu.max.burst": "0",
            "cpu.weight": "100",
            "memory.max": "max",
            "memory.high": "max",
            "cpuset.cpus.effective": missing,
        }
        host = {
            "kernel": "x",
            "machine": "x",
            "governor": "performance",
            "siblings": "0,8",
            "core_id": "0",
            "package_id": "0",
            "online": "0-15",
            "cpu_identity": ["test"],
            "cgroup_mount_root": "/",
            "cgroup_mount_path": "/cg",
            "cgroup": "0::/parent/leaf",
            "boot_id": "boot",
            "cgroup_mount_id": 7,
            "cgroup_nested_mounts": [],
            "cgroup_namespace": {
                "status": "INITIAL",
                "id": 5,
                "type": 0x02000000,
                "inode": 4026531835,
            },
            "cgroup_ancestry": [leaf, parent, root],
        }
        self.assertTrue(overhead.controls_supported(host))
        leaf["cpu.max"] = missing
        self.assertFalse(overhead.controls_supported(host))
        leaf["cpu.max"] = "max 100000"
        parent["cgroup.subtree_control"] = missing
        self.assertFalse(overhead.controls_supported(host))
        parent["cgroup.subtree_control"] = "cpu memory cpuset"
        self.assertFalse(overhead.controls_supported(host))
        parent["cgroup.subtree_control"] = "cpu memory"
        root["cpuset.cpus.effective"] = missing
        self.assertFalse(overhead.controls_supported(host))
        root["cpuset.cpus.effective"] = "0-15"
        host["cgroup_mount_root"] = "/hidden-parent"
        self.assertFalse(overhead.controls_supported(host))
        host["cgroup_mount_root"] = "/"
        host["cgroup_namespace"]["id"] = 6
        self.assertFalse(overhead.controls_supported(host))
        host["cgroup_namespace"]["id"] = 5
        host["cgroup"] = "0::/parent/leaf\n5:cpu:/legacy"
        self.assertFalse(overhead.controls_supported(host))
        host["cgroup"] = "0::/parent/leaf"
        leaf["memory.high"] = missing
        self.assertFalse(overhead.controls_supported(host))
        leaf["memory.high"] = {"status": "UNSUPPORTED", "errno": 13}
        self.assertFalse(overhead.controls_supported(host))
        leaf["memory.high"] = "max"
        leaf["mount_id"] = 8
        self.assertFalse(overhead.controls_supported(host))
        leaf["mount_id"] = 7
        host["cgroup_nested_mounts"] = ["/cg/parent"]
        self.assertFalse(overhead.controls_supported(host))
        host["cgroup_nested_mounts"] = []
        host["cgroup"] = "0::/another/leaf"
        self.assertFalse(overhead.controls_supported(host))
        host["cgroup"] = "0::/parent/leaf"
        leaf["device"] = 10
        self.assertFalse(overhead.controls_supported(host))
        leaf["device"] = 9
        host["cgroup"] = "0::/"
        host["cgroup_ancestry"] = [root]
        self.assertTrue(overhead.controls_supported(host))

    def test_namespace_api_requires_initial_id_type_and_inode(self):
        def ioctl(_fd, request, buffer=None, *_args):
            if request == 0xB703:
                return 0x02000000
            buffer[:] = (5).to_bytes(8, byteorder=__import__("sys").byteorder)
            return 0

        with mock.patch.object(overhead.os, "open", return_value=42), mock.patch.object(
            overhead.os, "close"
        ), mock.patch.object(
            overhead.os, "fstat", return_value=SimpleNamespace(st_ino=0xEFFFFFFB)
        ), mock.patch.object(
            overhead.fcntl, "ioctl", side_effect=ioctl
        ):
            self.assertEqual(overhead.cgroup_namespace()["status"], "INITIAL")
        with mock.patch.object(overhead.os, "open", side_effect=OSError("unavailable")):
            self.assertEqual(overhead.cgroup_namespace()["status"], "UNSUPPORTED")
        with mock.patch.object(overhead.os, "open", side_effect=OSError("unavailable")):
            self.assertIsNone(overhead.directory_mount_identity("/missing")["mount_id"])

    def test_cgroup_mount_mapping_rejects_nested_and_ambiguous_mounts(self):
        root = "49 1 0:31 / /sys/fs/cgroup ro - cgroup2 cgroup rw"
        parsed = overhead.cgroup_mount(root)
        self.assertEqual(parsed, {"root": "/", "id": 49, "nested": []})
        nested = root + "\n50 49 0:31 /x /sys/fs/cgroup/x ro - cgroup2 cgroup rw"
        self.assertEqual(overhead.cgroup_mount(nested)["nested"], ["/sys/fs/cgroup/x"])
        self.assertIsNone(overhead.cgroup_mount(root + "\n" + root)["id"])
        self.assertIsNone(overhead.cgroup_mount(root + "\nmalformed")["id"])
        escaped = root + "\n50 1 0:32 / /unrelated\\040space ro - tmpfs tmpfs rw"
        self.assertIsNone(overhead.cgroup_mount(escaped)["id"])

    def test_manifest_cannot_self_authorize(self):
        manifest = {
            "schema": "perf-obs-02-overhead-v1",
            "plan_seed": 3,
            "plan": overhead.make_plan(3),
            "provenance_status": "VERIFIED",
            "_provenance_authorized": True,
        }
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "manifest.json"
            path.write_text(json.dumps(manifest))
            loaded = overhead.verify_manifest(path, overhead.sha256(path))
            self.assertIs(loaded["_provenance_authorized"], False)

    def test_partial_build_evidence_yields_non_authorizing_draft(self):
        head = "b85c813c99dbea19683d7404c73eb74452b619c3"
        source = {"head": head, "changed_files": []}
        fixtures = {
            name: {
                "path": f"/{name}/perf",
                "sha256": "pin",
                "dynamic_libraries": ["libs"],
            }
            for name in ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
        }
        evidence = {
            "source": source,
            "fixtures": fixtures,
            "build_commands": {"fixed": []},
            "matched_complete_commands": {"product": {"status": "MATCHED"}},
        }
        check = {
            "status": "PARTIAL_VERIFIED",
            "authorizes_run": False,
            "release_eligible": False,
        }
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory) / "draft"
            args = SimpleNamespace(
                out=str(out),
                cpu=0,
                seed=3,
                build_evidence="/record.json",
                build_evidence_sha256="pin",
            )
            host = {"caller_affinity": [0]}
            with mock.patch.object(
                overhead, "environment", return_value=host
            ), mock.patch.object(
                overhead, "controls_supported", return_value=True
            ), mock.patch.object(
                overhead, "source_identity", return_value=source
            ), mock.patch.object(
                overhead, "load_build_record", return_value=(evidence, check)
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), redirect_stdout(
                io.StringIO()
            ):
                overhead.freeze(args)
            manifest = json.loads((out / "manifest.json").read_text())
            self.assertEqual(manifest["status"], "UNSUPPORTED")
            self.assertEqual(manifest["provenance_status"], "PARTIAL_VERIFIED")
            self.assertEqual(manifest["build_evidence"]["sha256"], "pin")
            self.assertEqual(manifest["resolved_libraries"]["ordinary"], ["libs"])
            self.assertEqual(manifest["plan"], overhead.make_plan(3))
            run_args = SimpleNamespace(
                manifest=str(out / "manifest.json"),
                manifest_sha256=overhead.sha256(out / "manifest.json"),
            )
            with self.assertRaises(ValueError):
                overhead.run(run_args)
            self.assertFalse((out / "receipts.jsonl").exists())

    def test_draft_freeze_rejects_mismatched_evidence(self):
        source = {"head": "b85c813c99dbea19683d7404c73eb74452b619c3"}
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory) / "draft"
            args = SimpleNamespace(
                out=str(out),
                cpu=0,
                seed=3,
                build_evidence="/record.json",
                build_evidence_sha256="pin",
            )
            host = {"caller_affinity": [0]}
            bad = {
                "status": "PARTIAL_VERIFIED",
                "authorizes_run": True,
                "release_eligible": False,
            }
            with mock.patch.object(
                overhead, "environment", return_value=host
            ), mock.patch.object(
                overhead, "controls_supported", return_value=True
            ), mock.patch.object(
                overhead, "source_identity", return_value=source
            ), mock.patch.object(
                overhead, "load_build_record", return_value=({"source": source}, bad)
            ), self.assertRaises(
                ValueError
            ):
                overhead.freeze(args)
            self.assertFalse(out.exists())

    def test_exact_sign_interval_respects_familywise_alpha(self):
        interval = overhead.sign_interval(list(range(1, 17)), 0.05 / 8)
        self.assertEqual((interval["lower"], interval["upper"]), (3, 14))
        self.assertGreaterEqual(interval["coverage"], 1 - 0.05 / 8)
        self.assertIsNone(overhead.sign_interval([1, 2, 3], 0.05 / 8))

    def test_pair_rejects_bad_or_mismatched_work(self):
        base = {
            "status": "ok",
            "completed_operations": 128,
            "elements": 1310720,
            "segment_elements": 4096,
            "requested_inflight": 1,
            "cache_protocol": "warm",
            "checksum": 838205440,
            "process_cpu_ns": 100,
            "wall_ns": 100,
        }
        candidate = dict(base, process_cpu_ns=120, wall_ns=200)
        result = overhead.pair_effect(base, candidate)
        self.assertEqual(result["cpu_ratio"], 1.2)
        self.assertEqual(result["throughput_ratio"], 0.5)
        base["checksum"] = 42
        candidate["checksum"] = 42
        self.assertIsNone(overhead.pair_effect(base, candidate))
        base["checksum"] = 838205440
        candidate["checksum"] = 43
        self.assertIsNone(overhead.pair_effect(base, candidate))
        candidate["checksum"] = 838205440
        candidate["status"] = "invalid"
        self.assertIsNone(overhead.pair_effect(base, candidate))

    def test_changed_libraries_invalidate_attempt_and_do_not_stop_plan(self):
        plan = overhead.make_plan(3)[:1]
        manifest = {
            "_provenance_authorized": True,
            "provenance_status": "VERIFIED",
            "plan": plan,
            "host": {"fixed": True},
            "cpu": 0,
            "source": {"head": "synthetic"},
            "script_sha256": "pin",
            "binaries": {
                "ordinary": {"path": "/ordinary", "sha256": "pin"},
                "instrumented": {"path": "/instrumented", "sha256": "pin"},
            },
            "resolved_libraries": {"ordinary": ["libs"], "instrumented": ["libs"]},
            "taskset": {"path": "/taskset", "sha256": "pin"},
            "child_environment": {},
            "work": overhead.WORK,
            "timeout_seconds_per_arm": 1,
        }
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(
                manifest=str(Path(directory) / "manifest.json"), manifest_sha256="pin"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "environment", return_value=manifest["host"]
            ), mock.patch.object(
                overhead, "source_identity", return_value=manifest["source"]
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), mock.patch.object(
                overhead,
                "resolved_libraries",
                side_effect=[["libs"], ["changed"], ["libs"], ["libs"]],
            ), mock.patch.object(
                overhead, "body_valid", return_value=True
            ), mock.patch.object(
                overhead.subprocess,
                "run",
                return_value=SimpleNamespace(returncode=0, stdout="{}", stderr=""),
            ), redirect_stdout(
                io.StringIO()
            ):
                overhead.run(args)
            records = [
                json.loads(line)
                for line in (Path(directory) / "receipts.jsonl")
                .read_text()
                .splitlines()
            ]
            self.assertEqual(records[1]["status"], "INVALID")
            self.assertEqual(records[1]["resolved_libraries_after"], ["changed"])
            self.assertEqual(records[3]["status"], "VALID")

    def test_library_timeouts_preserve_outcomes_and_continue(self):
        import subprocess

        plan = overhead.make_plan(3)[:1]
        manifest = {
            "_provenance_authorized": True,
            "provenance_status": "VERIFIED",
            "plan": plan,
            "host": {"fixed": True},
            "cpu": 0,
            "source": {"head": "synthetic"},
            "script_sha256": "pin",
            "binaries": {
                "ordinary": {"path": "/ordinary", "sha256": "pin"},
                "instrumented": {"path": "/instrumented", "sha256": "pin"},
            },
            "resolved_libraries": {"ordinary": ["libs"], "instrumented": ["libs"]},
            "taskset": {"path": "/taskset", "sha256": "pin"},
            "child_environment": {},
            "work": overhead.WORK,
            "timeout_seconds_per_arm": 1,
        }
        failure = subprocess.TimeoutExpired("ldd", 5)
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(
                manifest=str(Path(directory) / "manifest.json"), manifest_sha256="pin"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "environment", return_value=manifest["host"]
            ), mock.patch.object(
                overhead, "source_identity", return_value=manifest["source"]
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), mock.patch.object(
                overhead, "resolved_libraries", side_effect=[failure, ["libs"], failure]
            ), mock.patch.object(
                overhead, "body_valid", return_value=True
            ), mock.patch.object(
                overhead.subprocess,
                "run",
                return_value=SimpleNamespace(returncode=0, stdout="{}", stderr=""),
            ) as process, redirect_stdout(
                io.StringIO()
            ):
                overhead.run(args)
            records = [
                json.loads(line)
                for line in (Path(directory) / "receipts.jsonl")
                .read_text()
                .splitlines()
            ]
            self.assertEqual(
                [records[1]["status"], records[3]["status"]], ["NOT_RUN", "INVALID"]
            )
            self.assertIn("timed out", records[1]["identity_check_error"])
            self.assertIn("timed out", records[3]["identity_after_error"])
            self.assertEqual(process.call_count, 1)

    def test_environment_failures_are_journaled_and_plan_continues(self):
        plan = overhead.make_plan(3)[:2]
        manifest = {
            "_provenance_authorized": True,
            "provenance_status": "VERIFIED",
            "plan": plan,
            "host": {"fixed": True},
            "cpu": 0,
            "source": {"head": "synthetic"},
            "script_sha256": "pin",
            "binaries": {
                "ordinary": {"path": "/ordinary", "sha256": "pin"},
                "instrumented": {"path": "/instrumented", "sha256": "pin"},
            },
            "resolved_libraries": {"ordinary": ["libs"], "instrumented": ["libs"]},
            "taskset": {"path": "/taskset", "sha256": "pin"},
            "child_environment": {},
            "work": overhead.WORK,
            "timeout_seconds_per_arm": 1,
        }
        failure = OSError("environment unavailable")
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(
                manifest=str(Path(directory) / "manifest.json"), manifest_sha256="pin"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead,
                "environment",
                side_effect=[
                    failure,
                    manifest["host"],
                    failure,
                    manifest["host"],
                    manifest["host"],
                    manifest["host"],
                    manifest["host"],
                ],
            ), mock.patch.object(
                overhead, "source_identity", return_value=manifest["source"]
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), mock.patch.object(
                overhead, "resolved_libraries", return_value=["libs"]
            ), mock.patch.object(
                overhead, "body_valid", return_value=True
            ), mock.patch.object(
                overhead.subprocess,
                "run",
                return_value=SimpleNamespace(returncode=0, stdout="{}", stderr=""),
            ) as process, redirect_stdout(
                io.StringIO()
            ):
                overhead.run(args)
            records = [
                json.loads(line)
                for line in (Path(directory) / "receipts.jsonl")
                .read_text()
                .splitlines()
            ]
            self.assertEqual(
                [records[index]["status"] for index in (1, 3, 5, 7)],
                ["NOT_RUN", "INVALID", "VALID", "VALID"],
            )
            self.assertIn("environment unavailable", records[1]["host_before_error"])
            self.assertIn("environment unavailable", records[3]["host_after_error"])
            self.assertEqual(process.call_count, 3)

    def test_untrusted_binary_is_not_loaded_for_library_inspection(self):
        plan = overhead.make_plan(3)[:1]
        manifest = {
            "_provenance_authorized": True,
            "provenance_status": "VERIFIED",
            "plan": plan,
            "host": {"fixed": True},
            "cpu": 0,
            "source": {"head": "synthetic"},
            "script_sha256": "pin",
            "binaries": {
                "ordinary": {"path": "/ordinary", "sha256": "pin"},
                "instrumented": {"path": "/instrumented", "sha256": "pin"},
            },
            "resolved_libraries": {"ordinary": ["libs"], "instrumented": ["libs"]},
            "taskset": {"path": "/taskset", "sha256": "pin"},
            "child_environment": {},
            "work": overhead.WORK,
            "timeout_seconds_per_arm": 1,
        }
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(
                manifest=str(Path(directory) / "manifest.json"), manifest_sha256="pin"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "environment", return_value=manifest["host"]
            ), mock.patch.object(
                overhead, "sha256", return_value="wrong"
            ), mock.patch.object(
                overhead, "resolved_libraries"
            ) as inspect, mock.patch.object(
                overhead.subprocess, "run"
            ) as process, redirect_stdout(
                io.StringIO()
            ):
                overhead.run(args)
            inspect.assert_not_called()
            process.assert_not_called()
            records = [
                json.loads(line)
                for line in (Path(directory) / "receipts.jsonl")
                .read_text()
                .splitlines()
            ]
            self.assertEqual(
                [records[1]["status"], records[3]["status"]], ["NOT_RUN", "NOT_RUN"]
            )

    def test_synthetic_failed_arm_does_not_stop_fixed_plan(self):
        plan = overhead.make_plan(20261208)
        manifest = {
            "_provenance_authorized": True,
            "provenance_status": "VERIFIED",
            "plan": plan,
            "host": {"fixed": True},
            "cpu": 0,
            "source": {"head": "synthetic"},
            "script_sha256": "pin",
            "binaries": {
                "ordinary": {"path": "/ordinary", "sha256": "pin"},
                "instrumented": {"path": "/instrumented", "sha256": "pin"},
            },
            "taskset": {"path": "/taskset", "sha256": "pin"},
            "resolved_libraries": {"ordinary": ["libs"], "instrumented": ["libs"]},
            "child_environment": {},
            "work": overhead.WORK,
            "timeout_seconds_per_arm": 1,
        }
        calls = []

        def fake_process(command, **_kwargs):
            calls.append(command)
            body = {
                "status": "ok",
                "arm": command[4],
                "runtime_hooks_compiled": command[3] == "/instrumented",
                "segments_per_operation": 320,
                "effective_segment_limit": 4096,
                "combined_buffer_bytes": 10485760,
                "buffer_alignment_bytes": 64,
                "release_eligible": False,
                "useful_work_check": "PASS",
                "mode": "diagnostic" if "--diagnostic" in command else "primary",
                "placement": {"status": "matched_at_snapshots", "expected_cpu": 0},
                "completed_operations": 128,
                "elements": 1310720,
                "segment_elements": 4096,
                "requested_inflight": 1,
                "cache_protocol": "warm",
                "checksum": 838205440,
                "process_cpu_ns": 100,
                "wall_ns": 100,
            }
            if len(calls) == 1:
                return SimpleNamespace(
                    returncode=1, stdout="", stderr="synthetic failure"
                )
            return SimpleNamespace(returncode=0, stdout=json.dumps(body), stderr="")

        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(
                manifest=str(Path(directory) / "manifest.json"), manifest_sha256="pin"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "environment", return_value=manifest["host"]
            ), mock.patch.object(
                overhead, "source_identity", return_value=manifest["source"]
            ), mock.patch.object(
                overhead, "resolved_libraries", return_value=["libs"]
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), mock.patch.object(
                overhead.subprocess, "run", side_effect=fake_process
            ), redirect_stdout(
                io.StringIO()
            ):
                overhead.run(args)
                overhead.analyze(args)
            records = [
                json.loads(line)
                for line in (Path(directory) / "receipts.jsonl")
                .read_text()
                .splitlines()
            ]
            report = json.loads((Path(directory) / "report.json").read_text())
            self.assertEqual(len(calls), 160)
            self.assertEqual(len(records), 320)
            self.assertEqual(records[0]["event"], "STARTED")
            self.assertEqual(records[1]["status"], "INVALID")
            self.assertTrue(all(item["status"] == "VALID" for item in records[3::2]))
            self.assertEqual(
                sum(len(group["invalid_pair_ids"]) for group in report["groups"]), 1
            )
            self.assertEqual(report["not_run_attempts"], [])
            self.assertEqual(report["interrupted_attempts"], [])
            report_path = Path(directory) / "report.json"
            report_path.unlink()
            unqualified = dict(manifest, _provenance_authorized=False)
            with mock.patch.object(
                overhead, "verify_manifest", return_value=unqualified
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), redirect_stdout(
                io.StringIO()
            ):
                overhead.analyze(args)
            unqualified_report = json.loads(report_path.read_text())
            self.assertTrue(
                all(
                    group["status"] == "UNSUPPORTED"
                    for group in unqualified_report["groups"]
                )
            )
            self.assertEqual(unqualified_report["provenance_status"], "UNSUPPORTED")
            report_path.unlink()
            report_path = Path(directory) / "report.json"
            receipt_path = Path(directory) / "receipts.jsonl"
            tampered = [dict(record) for record in records]
            tampered[3]["resolved_libraries_after"] = ["tampered"]
            receipt_path.write_text(
                "\n".join(json.dumps(item) for item in tampered) + "\n"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), redirect_stdout(
                io.StringIO()
            ):
                overhead.analyze(args)
            amended = json.loads(report_path.read_text())
            outcome = next(
                item
                for item in amended["attempt_outcomes"]
                if item["pair_id"] == records[3]["pair_id"]
                and item["arm"] == records[3]["arm"]
            )
            self.assertEqual(outcome["stored_status"], "VALID")
            self.assertEqual(outcome["status"], "INVALID")
            report_path.unlink()
            receipt_path = Path(directory) / "receipts.jsonl"
            report_path = Path(directory) / "report.json"
            receipt_path.write_text(
                "\n".join(json.dumps(item) for item in records[:-3]) + "\n"
            )
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), redirect_stdout(
                io.StringIO()
            ):
                overhead.analyze(args)
            interrupted = json.loads(report_path.read_text())
            self.assertEqual(len(interrupted["interrupted_attempts"]), 1)
            self.assertEqual(len(interrupted["not_run_attempts"]), 1)
            report_path.unlink()
            with receipt_path.open("a") as stream:
                stream.write(json.dumps(records[0]) + "\n")
            with mock.patch.object(
                overhead, "verify_manifest", return_value=manifest
            ), mock.patch.object(
                overhead, "sha256", return_value="pin"
            ), self.assertRaises(
                ValueError
            ):
                overhead.analyze(args)


if __name__ == "__main__":
    unittest.main()
