from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from compiler_diagnostics import affine_temporal_body
from compiler_experiment import check_training, verify_pair

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "cpu-workloads"))
import compiler_build


class CompilerExperimentTests(unittest.TestCase):
    def test_shared_adapter_inputs_change_source_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            subprocess.run(
                ["git", "init", "--quiet", str(root)], check=True, capture_output=True
            )
            (root / "benchmarks").mkdir()
            with patch.object(compiler_build, "ROOT", root):
                initial = compiler_build.source_digest()
                for name in ("adapter-identity.cmake", "adapter-identity.cpp.in"):
                    path = root / "benchmarks" / name
                    path.write_text("changed build input\n", encoding="utf-8")
                    updated = compiler_build.source_digest()
                    self.assertNotEqual(initial, updated)
                    initial = updated

    def test_pgo_requires_disjoint_seeds_and_profile_identity(self):
        baseline = {"source_sha256": "source", "toolchain": {"clang": "version"}}
        candidate = {"merged_profile": {"sha256": "profile"}}
        training = (
            baseline | candidate | {"status": "PASS", "training_design": [("ts", 101)]}
        )
        check_training(training, baseline, candidate, [503, 701])
        with self.assertRaisesRegex(ValueError, "held-out"):
            check_training(training, baseline, candidate, [101, 701])
        with self.assertRaisesRegex(ValueError, "provenance"):
            check_training(
                training | {"merged_profile": {"sha256": "different"}},
                baseline,
                candidate,
                [503, 701],
            )

    def test_pair_requires_identical_work(self):
        verify_pair([{"checksum": 1}, {"checksum": 1}])
        with self.assertRaisesRegex(ValueError, "checksum"):
            verify_pair([{"checksum": 1}, {"checksum": 2}])

    def test_mca_uses_affine_temporal_body(self):
        text = """
   42850: vmovups %ymm0, (%r14,%r13)
   42856: addq $0x20, %r13
   42864: vmulps (%rdi,%r13), %ymm1, %ymm0
   4286a: vaddps %ymm2, %ymm0, %ymm0
   42873: vmovntps %ymm0, (%r14,%r13)
"""
        self.assertEqual(
            affine_temporal_body(text),
            [
                "vmulps (%rdi,%r13), %ymm1, %ymm0",
                "vaddps %ymm2, %ymm0, %ymm0",
                "vmovups %ymm0, (%r14,%r13)",
            ],
        )
        with self.assertRaisesRegex(ValueError, "SIMD"):
            affine_temporal_body("no disassembly")
