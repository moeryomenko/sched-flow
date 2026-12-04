"""CLI regressions for sample geometry and receipt verification."""

import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

from scan_prime import warm_prime_sum


ROOT = Path(__file__).parent / "sample-workloads"


def command(script, *args):
    return subprocess.run(
        [sys.executable, "-B", ROOT / script, *map(str, args)],
        capture_output=True,
        text=True,
        timeout=30,
    )


class PlanTests(unittest.TestCase):
    def test_scan_named_llc_is_attainable_and_beyond_cap_is_explicit(self):
        for llc, expected in (
            (96 << 20, "planned-unqualified"),
            (128 << 20, "unsupported"),
        ):
            with self.subTest(llc=llc):
                result = command("sample_design.py", "--llc-bytes", llc)
                self.assertEqual(result.returncode, 0, result.stderr)
                cells = json.loads(result.stdout)["cases"]["sequential-scan"][
                    "geometries"
                ]
                larger = [
                    cell for cell in cells if cell["working_set"] == "exceeds-llc"
                ]
                self.assertEqual(len(larger), 6)
                for cell in larger:
                    self.assertEqual(cell["status"], expected)
                    if expected == "planned-unqualified":
                        self.assertGreater(4 * cell["elements"], llc)
                    else:
                        self.assertTrue(cell["reason"])

    def test_offline_scan_rejects_mislabeled_extent(self):
        result = command(
            "native_blocks.py",
            "ledgers",
            "scan",
            "nominal",
            "--master",
            43,
            "--pair",
            0,
            "--blocks",
            1,
            "--cache",
            "warm",
            "--working-set",
            "exceeds-llc",
            "--llc-bytes",
            96 << 20,
            "--elements",
            4096,
            "--deadline-ns",
            4_000_000,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not satisfy", result.stderr)


def reference_prime(size, seed, line_bytes):
    """Scalar binary32 oracle; no materialized work buffer."""
    wide = size > 1 << 24
    mask = 0x1FFFFFF if wide else 0xFFFFFF
    bias = 0x1000000 if wide else 0x800000

    def word(index):
        source = ((index * 0x9E3779 + seed) & mask) - bias
        if wide:
            source *= 0.5
        return struct.unpack("<I", struct.pack("<f", source))[0]

    return sum(map(word, range(0, size, line_bytes // 4))) + word(size - 1)


class ScanPrimeTests(unittest.TestCase):
    def test_integer_and_half_integer_recipes_match_scalar_binary32(self):
        for size, line in (
            (1, 4),
            (16, 64),
            (17, 64),
            (4096, 4),
            (4097, 32),
            (4113, 128),
            (1 << 24, 1024),
            ((1 << 24) + 1, 1024),
            (1 << 25, 1024),
        ):
            for seed in (0, 43, 0x1000000, 0xFFFFFFFF):
                with self.subTest(size=size, line=line, seed=seed):
                    self.assertEqual(
                        warm_prime_sum({"buffer_elements": size, "seed": seed}, line),
                        reference_prime(size, seed, line),
                    )


@unittest.skipUnless(
    os.environ.get("SCHED_FLOW_SCAN_BINARY"), "requires native scan binary"
)
class ScanAuditTests(unittest.TestCase):
    def test_warm_prime_audit_with_alternate_seeds_and_partial_last_lines(self):
        cpu = min(os.sched_getaffinity(0))
        with tempfile.TemporaryDirectory() as output:
            files = [Path(output) / f"{arm}.ndjson" for arm in ("fixed", "candidate")]
            for seed, size in ((0, 4097), (0xFFFFFFFF, 4113)):
                flags = (
                    "--blocks",
                    1,
                    "--pair",
                    0,
                    "--master",
                    seed,
                    "--cache",
                    "warm",
                    "--working-set",
                    "fits-llc",
                )
                for path, arm in zip(files, ("fixed", "candidate"), strict=True):
                    result = command(
                        "native_blocks.py",
                        "development",
                        "scan",
                        "nominal",
                        os.environ["SCHED_FLOW_SCAN_BINARY"],
                        "--arm",
                        arm,
                        "--mode",
                        "observe",
                        "--cpu",
                        cpu,
                        "--deadline-ns",
                        4_000_000,
                        "--count",
                        4,
                        "--cutoff-ns",
                        10_000_000,
                        "--elements",
                        size,
                        *flags,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    raw = json.loads(result.stdout)["raw"]
                    self.assertEqual(
                        raw["cache_preparation"]["prime_sum"],
                        reference_prime(size, seed, raw["llc"]["line_bytes"]),
                    )
                    path.write_text(result.stdout)
                result = command(
                    "native_blocks.py", "audit", "scan", "nominal", *files, *flags
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)["status"], "inconclusive")

    def test_native_parser_accepts_named_above_llc_ledger_without_allocating_buffer(
        self,
    ):
        result = command(
            "native_blocks.py",
            "ledgers",
            "scan",
            "nominal",
            "--master",
            43,
            "--pair",
            0,
            "--blocks",
            1,
            "--cache",
            "cold",
            "--working-set",
            "exceeds-llc",
            "--llc-bytes",
            96 << 20,
            "--deadline-ns",
            4_000_000,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        ledger = json.loads(result.stdout)["ledger"]
        rows = [
            f"{ledger['window_ns']} {ledger['seed']} {ledger['elements']} "
            f"{ledger['buffer_elements']} {len(ledger['offers'])}"
        ]
        rows.extend(
            f"{offer['id']} {offer['offer_ns']} {offer['start_index']}"
            for offer in ledger["offers"]
        )
        result = subprocess.run(
            [os.environ["SCHED_FLOW_SCAN_BINARY"], "--validate-input"],
            input="\n".join(rows) + "\n",
            capture_output=True,
            text=True,
            timeout=5,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            json.loads(result.stdout)["buffer_elements"], ledger["buffer_elements"]
        )

    def test_deferred_native_scan_keeps_acceptance_from_completed_rows(self):
        cpu = min(os.sched_getaffinity(0))
        flags = (
            "--blocks",
            1,
            "--pair",
            0,
            "--master",
            43,
            "--cache",
            "warm",
            "--working-set",
            "fits-llc",
        )
        with tempfile.TemporaryDirectory() as output:
            files = [Path(output) / f"{arm}.ndjson" for arm in ("fixed", "candidate")]
            for path, arm in zip(files, ("fixed", "candidate"), strict=True):
                result = command(
                    "native_blocks.py",
                    "development",
                    "scan",
                    "nominal",
                    os.environ["SCHED_FLOW_SCAN_BINARY"],
                    "--arm",
                    arm,
                    "--mode",
                    "observe",
                    "--cpu",
                    cpu,
                    "--deadline-ns",
                    4_000_000,
                    "--count",
                    36,
                    "--cutoff-ns",
                    38_000_000,
                    "--elements",
                    4096,
                    "--defer-trace-drain",
                    *flags,
                )
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertEqual(json.loads(result.stdout)["status"], "trace-loss")
                path.write_text(result.stdout)
            result = command(
                "native_blocks.py", "audit", "scan", "nominal", *files, *flags
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads(result.stdout)
            for arm in summary["arms"].values():
                scan = arm["classes"]["scan"]
                self.assertGreater(scan["acceptance_timestamp_missing"], 0)
                self.assertGreater(scan["acceptance_established_by_terminal"], 0)
                self.assertGreaterEqual(scan["accepted"], scan["completed"])
                self.assertEqual(arm["problems"]["trace-loss"], 1)

            captures = [path.read_text() for path in files]
            for label, diagnostic in (
                ("per-attempt", "per-attempt"),
                ("cache omitted", "cache"),
                ("LLC omitted", "LLC"),
                ("raw flag omitted", "drain"),
                ("control flag omitted", "drain"),
                ("flags disagree", "drain"),
                ("invalid warm sum", "invalid"),
                ("zero warm sum", "prime sum"),
                ("wrong positive warm sum", "prime sum"),
            ):
                with self.subTest(label=label):
                    for path, saved in zip(files, captures, strict=True):
                        receipt = json.loads(saved)
                        raw, control = receipt["raw"], receipt["control"]
                        if label == "per-attempt":
                            raw["deferred_trace_drain"] = control[
                                "defer_trace_drain"
                            ] = False
                        elif label == "cache omitted":
                            del raw["cache_preparation"]
                        elif label == "LLC omitted":
                            del raw["llc"]
                        elif label == "raw flag omitted":
                            del raw["deferred_trace_drain"]
                        elif label == "control flag omitted":
                            del control["defer_trace_drain"]
                        elif label == "flags disagree":
                            control["defer_trace_drain"] = False
                        elif label == "invalid warm sum":
                            raw["cache_preparation"]["prime_sum"] = -1
                        elif label == "zero warm sum":
                            raw["cache_preparation"]["prime_sum"] = 0
                        else:
                            raw["cache_preparation"]["prime_sum"] += 1
                        path.write_text(json.dumps(receipt) + "\n")
                    invalid = command(
                        "native_blocks.py", "audit", "scan", "nominal", *files, *flags
                    )
                    self.assertEqual(invalid.returncode, 2, invalid.stdout)
                    self.assertIn(diagnostic, invalid.stderr)

            for path, saved in zip(files, captures, strict=True):
                receipt = json.loads(saved)
                for key in (
                    "deferred_trace_drain",
                    "cache_preparation",
                    "llc",
                    "policy",
                ):
                    del receipt["raw"][key]
                for key in (
                    "defer_trace_drain",
                    "target_llc_bytes",
                    "policy_evidence_version",
                ):
                    del receipt["control"][key]
                receipt.pop("effective")
                receipt["resources"].pop("resource_limits")
                path.write_text(json.dumps(receipt) + "\n")
            legacy = command(
                "native_blocks.py", "audit", "scan", "nominal", *files, *flags
            )
            self.assertEqual(legacy.returncode, 0, legacy.stderr)
            for name, arm in json.loads(legacy.stdout)["arms"].items():
                self.assertEqual(arm["classes"], summary["arms"][name]["classes"])
                self.assertEqual(arm["problems"]["legacy-scan-cache-unavailable"], 1)


@unittest.skipUnless(
    os.environ.get("SCHED_FLOW_CPU_WORKLOADS_BINARY"), "requires native CPU binary"
)
class CpuAuditTests(unittest.TestCase):
    def test_audit_checks_effective_contrast_and_rejects_mislabeled_arm(self):
        cpus = sorted(os.sched_getaffinity(0))
        cpu = cpus[0]
        siblings = Path(
            f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list"
        )
        shared = runpy.run_path(str(ROOT.parent / "cpu-workloads/cpu_workloads.py"))
        producer = next(
            other
            for other in cpus
            if other not in shared["cpu_list"](siblings.read_text())
        )
        flags = (
            "--blocks",
            1,
            "--pair",
            0,
            "--master",
            43,
            "--cache",
            "warm",
            "--working-set",
            "fits-llc",
        )
        with tempfile.TemporaryDirectory() as output:
            files = [Path(output) / f"{arm}.ndjson" for arm in ("fixed", "candidate")]

            def replay(path, arm, mode, prefetch):
                result = command(
                    "native_blocks.py",
                    "development",
                    "affine-chase",
                    "nominal",
                    os.environ["SCHED_FLOW_CPU_WORKLOADS_BINARY"],
                    "--arm",
                    arm,
                    "--mode",
                    mode,
                    "--prefetch",
                    prefetch,
                    "--cpu",
                    cpu,
                    "--producer-cpu",
                    producer,
                    "--deadline-ns",
                    4_000_000,
                    "--count",
                    6,
                    "--cutoff-ns",
                    10_000_000,
                    "--elements",
                    4096,
                    *flags,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                path.write_text(result.stdout)

            def audit():
                return command(
                    "native_blocks.py",
                    "audit",
                    "affine-chase",
                    "nominal",
                    *files,
                    *flags,
                )

            replay(files[0], "fixed", "observe", "demand")
            replay(files[1], "candidate", "fixed", "demand")
            valid = audit()
            self.assertEqual(valid.returncode, 0, valid.stderr)
            self.assertEqual(json.loads(valid.stdout)["contrast"], "admission")
            changed = json.loads(files[1].read_text())
            changed["requested"]["mode"] = "observe"
            files[1].write_text(json.dumps(changed) + "\n")
            invalid = audit()
            self.assertEqual(invalid.returncode, 2, invalid.stdout)
            self.assertIn("effective CPU mode", invalid.stderr)
            replay(files[1], "candidate", "fixed", "next")
            invalid = audit()
            self.assertEqual(invalid.returncode, 2, invalid.stdout)
            self.assertIn("more than one effective mode", invalid.stderr)


@unittest.skipUnless(
    os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires native pressure binary"
)
class MemoryAuditTests(unittest.TestCase):
    def test_audit_rederives_cap_availability_and_json_identity(self):
        cpu = min(os.sched_getaffinity(0))
        with tempfile.TemporaryDirectory() as output:
            files = [Path(output) / f"{arm}.ndjson" for arm in ("fixed", "candidate")]
            for path, arm in zip(files, ("fixed", "candidate"), strict=True):
                result = command(
                    "native_blocks.py",
                    "development",
                    "memory",
                    "nominal",
                    os.environ["SCHED_FLOW_PRESSURE_BINARY"],
                    "--arm",
                    arm,
                    "--mode",
                    "memory",
                    "--cpu",
                    cpu,
                    "--deadline-ns",
                    4_000_000,
                    "--blocks",
                    1,
                    "--pair",
                    0,
                    "--master",
                    43,
                    "--no-observers",
                )
                self.assertEqual(result.returncode, 1, result.stderr)
                path.write_text(result.stdout)

            def audit():
                return command(
                    "native_blocks.py",
                    "audit",
                    "memory",
                    "nominal",
                    *files,
                    "--blocks",
                    1,
                    "--pair",
                    0,
                    "--master",
                    43,
                )

            original = files[1].read_text()
            valid = audit()
            self.assertEqual(valid.returncode, 0, valid.stderr)
            self.assertIn("required-observations-unavailable", valid.stdout)
            for mutation, diagnostic in (
                (
                    original.replace(
                        '"arm":"candidate"', '"arm":"fixed","arm":"candidate"', 1
                    ),
                    "duplicate JSON member",
                ),
                (
                    original.replace(
                        '"status":"required-observations-unavailable"',
                        '"status":"captured"',
                    ),
                    "status",
                ),
                (
                    original.replace(
                        '"peak_charge_bytes":3145728', '"peak_charge_bytes":3145729'
                    ),
                    "budget",
                ),
            ):
                with self.subTest(diagnostic=diagnostic):
                    self.assertNotEqual(mutation, original)
                    files[1].write_text(mutation)
                    result = audit()
                    self.assertEqual(result.returncode, 2, result.stdout)
                    self.assertIn(diagnostic, result.stderr)
