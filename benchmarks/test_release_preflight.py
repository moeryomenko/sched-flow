import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import release_preflight as release


class ReleasePlanTests(unittest.TestCase):
    def test_frozen_methodology_matches_manifest_and_rejects_tampering(self):
        manifest = release.load_manifest()
        original = release.METHODOLOGY.read_bytes()
        self.assertEqual(
            hashlib.sha256(original).hexdigest(), manifest["methodology_sha256"]
        )
        with tempfile.TemporaryDirectory() as temporary:
            altered = Path(temporary) / "methodology.md"
            altered.write_bytes(original + b"tampered\n")
            with patch.object(release, "METHODOLOGY", altered):
                with self.assertRaisesRegex(
                    ValueError, "frozen comparison methodology differs"
                ):
                    release.load_manifest()

    def test_lab_kernel_pin_matches_only_major_and_minor(self):
        lab = release.load_manifest()["lab"]
        for system, machine, version, matches in (
            ("Linux", "x86_64", "7.3.6-arch1-2", True),
            ("Linux", "x86_64", "7.3.7-arch1-1", True),
            ("Linux", "x86_64", "7.30.0", False),
            ("Linux", "x86_64", "8.3.0", False),
            ("Linux", "x86_64", "7.3invalid", False),
            ("Linux", "aarch64", "7.3.7", False),
            ("FreeBSD", "x86_64", "7.3.7", False),
        ):
            with self.subTest(system=system, machine=machine, version=version):
                uname = SimpleNamespace(system=system, machine=machine, release=version)
                self.assertEqual(release.matches_lab_kernel(uname, lab), matches)

    def test_pairs_balance_first_arm_and_never_relax_sample_floor(self):
        manifest = release.load_manifest()
        names = {row["family"] for row in manifest["workloads"]}
        self.assertEqual(len(names), 9)
        self.assertEqual(
            release.order(6),
            [
                ["fixed", "candidate"],
                ["candidate", "fixed"],
                ["fixed", "candidate"],
                ["candidate", "fixed"],
                ["fixed", "candidate"],
                ["candidate", "fixed"],
            ],
        )
        self.assertEqual(manifest["quality"]["minimum_completed_per_p99"], 10_000)

    def test_planner_distinguishes_planned_counts_from_unsupported_or_inapplicable(
        self,
    ):
        manifest = release.load_manifest()
        matrix = release.planning_matrix(manifest)
        self.assertEqual(len(matrix), 9)
        self.assertEqual(matrix["saturated-smt"]["status"], "unsupported")
        self.assertEqual(
            {row["load"] for row in matrix["cancel"]["geometries"]}, set(release.LOADS)
        )
        shutdown = matrix["shutdown"]["geometries"][0]
        self.assertEqual(
            shutdown["populations"]["sealed/work"]["status"], "inapplicable"
        )
        self.assertGreaterEqual(
            shutdown["populations"]["quiescence"]["expected_per_arm"], 10_000
        )

    def test_current_policy_controls_are_development_only(self):
        manifest = release.load_manifest()
        matrix = release.planning_matrix(manifest)
        for family in ("scan", "file", "cancel", "memory", "shutdown", "saturated-smt"):
            with self.subTest(family=family):
                self.assertTrue(matrix[family]["candidate_available"])
                self.assertNotEqual(matrix[family]["status"], "qualified")
        interfaces = manifest["interfaces"]
        self.assertEqual(interfaces["whole_arm_schema"], "paired-score-whole-arm-v1")
        self.assertEqual(interfaces["synthetic_dispatch"], "dispatch-fake")
        self.assertIsNone(interfaces["release_execution"])

    def test_deterministic_ramps_cannot_pass_effective_input_uniqueness_by_seed(self):
        manifest = release.load_manifest()
        llc = manifest["lab"]["effective_llc_bytes"]
        row = release.registered_row(manifest, "memory")
        first = release.generate(row, "overload", 27401, "default", llc)
        second = release.generate(row, "overload", 27402, "default", llc)
        self.assertEqual(release.work_digest(first), release.work_digest(second))
        self.assertEqual(first["geometry"], "overload")

    def test_command_defaults_to_a_blocked_receipt(self):
        run = subprocess.run(
            [sys.executable, "-B", str(Path(release.__file__)), "preflight"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(run.returncode, 2, run.stderr)
        receipt = json.loads(run.stdout)
        self.assertEqual(receipt["status"], "blocked")
        for condition in ("fixture", "contrast", "cohort", "quiet_slot"):
            self.assertIn(condition, receipt["missing"])
        self.assertFalse(receipt["authorizes_run"])

    def test_byte_hash_does_not_depend_on_file_name(self):
        payload = b"frozen exact bytes"
        self.assertEqual(release.digest(payload), hashlib.sha256(payload).hexdigest())

    def test_synthetic_cohort_commitments_reject_effective_input_reuse(self):
        manifest = release.load_manifest()
        sha = release.file_digest(release.MANIFEST)
        cohorts = {}
        for split in ("calibration", "held-out"):
            pairs = {
                label: {
                    "order": order,
                    "work_hmac_sha256": release.digest(
                        f"mock-work/{split}/{label}".encode()
                    ),
                    "ledger_hmac_sha256": release.digest(
                        f"mock-ledger/{split}/{label}".encode()
                    ),
                }
                for _, _, _, label, order in release.matrix(manifest, split)
            }
            cohorts[split] = {
                "manifest_sha256": sha,
                "split": split,
                "pairs": pairs,
                "key_sha256": release.digest(f"mock-key/{split}".encode()),
                "audit_key_sha256": release.digest(b"mock-audit"),
            }
        release.validate_cohorts(cohorts, manifest, sha)
        first = next(iter(cohorts["calibration"]["pairs"]))
        calibration = cohorts["calibration"]["pairs"][first]
        held_out = cohorts["held-out"]["pairs"][first]
        held_out["work_hmac_sha256"] = calibration["work_hmac_sha256"]
        with self.assertRaisesRegex(ValueError, "reused work_hmac_sha256"):
            release.validate_cohorts(cohorts, manifest, sha)

    def test_offline_custody_entry_points_refuse_keys_and_output(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            for args in (
                ["commitments", "held-out"],
                ["prepare-calibration", "--output", str(path / "forbidden-output")],
                ["open-held-out", "--output", str(path / "forbidden-output")],
            ):
                with self.subTest(command=args[0]):
                    run = subprocess.run(
                        [
                            sys.executable,
                            "-B",
                            str(Path(release.__file__)),
                            *args,
                            "--key-file",
                            str(path / "nonexistent-key"),
                            "--audit-key-file",
                            str(path / "nonexistent-audit-key"),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=5,
                        check=False,
                    )
                    self.assertEqual(run.returncode, 2, run.stderr)
                    receipt = json.loads(run.stdout)
                    self.assertEqual(receipt["status"], "blocked")
                    self.assertFalse(receipt["authorizes_run"])
                    self.assertIn("custody", receipt["missing"])
                    self.assertEqual(list(path.iterdir()), [])
