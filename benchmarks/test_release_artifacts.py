"""Defensive checks of the freeze and preflight CLI artifact gate."""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import release_preflight as release
from release_artifacts import ADAPTERS, LIBRARIES as SYSTEM_LIBRARIES, PACKAGE


CLI = Path(release.__file__)
LIBRARIES = (
    "liburing",
    "libc.so.6",
    "libm.so.6",
    "libgcc_s.so.1",
    "libstdc++.so.6",
    "ld-linux-x86-64.so.2",
)


def command(*args):
    return subprocess.run(
        [sys.executable, "-B", str(CLI), *map(str, args)],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )


class InvalidArtifacts(unittest.TestCase):
    def test_repinned_text_artifacts_are_rejected_at_both_entry_points(self):
        manifest_sha = release.file_digest(release.MANIFEST)
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            files = {}
            for name in sorted(
                release.BINARIES
                | set(LIBRARIES)
                | {
                    "features.json",
                    "toolchain.json",
                    "build-record",
                    "frozen-spec",
                }
            ):
                artifact = directory / name
                artifact.write_text(f"harmless text for {name}\n")
                artifact.chmod(0o700)
                files[name] = {
                    "path": str(artifact),
                    "sha256": release.file_digest(artifact),
                }
            checkout = CLI.parent.parent
            supplied = (
                checkout / ".agent/tasks/sched-flow-0o5.53.5/input/sched_flow.spec.md"
            )
            if supplied.is_file():
                files["frozen-spec"] = {
                    "path": str(supplied),
                    "sha256": release.file_digest(supplied),
                }
            result = command(
                "freeze-receipt",
                *(f"{name}={item['path']}" for name, item in files.items()),
            )
            self.assertEqual(result.returncode, 2, result.stdout)
            self.assertIn("ELF", result.stderr)
            receipt = directory / "freeze.json"
            receipt.write_text(
                json.dumps(
                    {
                        "revision": release.git(checkout, "rev-parse", "HEAD"),
                        "tree": release.git(checkout, "rev-parse", "HEAD^{tree}"),
                        "manifest_sha256": manifest_sha,
                        "files": files,
                    }
                )
            )
            result = command(
                "preflight",
                "--development",
                "--freeze",
                receipt,
                "--freeze-pin",
                hashlib.sha256(receipt.read_bytes()).hexdigest(),
            )
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn("ELF", json.loads(result.stdout)["missing"]["fixture"])


@unittest.skipUnless(
    os.environ.get("SCHED_FLOW_BENCH_TEST_BUILD")
    and os.environ.get("SCHED_FLOW_BENCH_TEST_SPEC"),
    "requires a fresh static-inspection fixture and the frozen spec",
)
class InstalledArtifactChecks(unittest.TestCase):
    def setUp(self):
        self.build = Path(os.environ["SCHED_FLOW_BENCH_TEST_BUILD"]).resolve()
        self.spec = Path(os.environ["SCHED_FLOW_BENCH_TEST_SPEC"]).resolve()
        self.checkout = CLI.parent.parent
        self.manifest_sha = release.file_digest(release.MANIFEST)

    def paths(self, root):
        package = root / "prefix" / PACKAGE
        return {
            **{role: root / directory / role for role, directory in ADAPTERS.items()},
            **{
                role: Path("/usr/lib") / name for role, name in SYSTEM_LIBRARIES.items()
            },
            "features.json": package / "features.json",
            "toolchain.json": package / "toolchain.json",
            "build-record": root / "build-record.json",
            "frozen-spec": self.spec,
        }

    def freeze(self, paths):
        return command(
            "freeze-receipt", *(f"{role}={path}" for role, path in paths.items())
        )

    def pin(self, path):
        return release.file_digest(path)

    def assert_rejected(self, paths, reason, scratch):
        result = self.freeze(paths)
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn(reason, result.stderr)
        receipt = scratch / "negative-receipt.json"
        receipt.write_text(
            json.dumps(
                {
                    "revision": release.git(self.checkout, "rev-parse", "HEAD"),
                    "tree": release.git(self.checkout, "rev-parse", "HEAD^{tree}"),
                    "manifest_sha256": self.manifest_sha,
                    "files": {
                        role: {"path": str(path), "sha256": self.pin(path)}
                        for role, path in paths.items()
                    },
                }
            )
        )
        for mode in ([], ["--development"]):
            result = command(
                "preflight",
                *mode,
                "--freeze",
                receipt,
                "--freeze-pin",
                self.pin(receipt),
            )
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn(reason, json.loads(result.stdout)["missing"]["fixture"])

    def copy_fixture(self, directory):
        shutil.copytree(self.build / "prefix", directory / "prefix", symlinks=True)
        for role, subdir in ADAPTERS.items():
            path = directory / subdir
            path.mkdir(exist_ok=True)
            shutil.copy2(self.build / subdir / role, path / role)
        shutil.copy2(self.build / "build-record.json", directory / "build-record.json")
        return self.paths(directory)

    def test_fresh_installed_artifacts_qualify_the_fixture_gate_only(self):
        result = self.freeze(self.paths(self.build))
        self.assertEqual(result.returncode, 0, result.stderr)
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            freeze = directory / "freeze.json"
            freeze.write_text(result.stdout)
            ledger = directory / "ledger.json"
            ledger.write_text(command("development-ledger", "file").stdout)
            args = ("--freeze", freeze, "--freeze-pin", self.pin(freeze))
            good = command(
                "preflight",
                "--development",
                "--family",
                "file",
                *args,
                "--ledger",
                ledger,
                "--ledger-pin",
                self.pin(ledger),
            )
            self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
            self.assertEqual(
                json.loads(good.stdout)["status"], "development-inputs-checked"
            )
            smt = command(
                "preflight", "--development", "--family", "saturated-smt", *args
            )
            self.assertEqual(smt.returncode, 0, smt.stdout + smt.stderr)
            smt_receipt = json.loads(smt.stdout)
            self.assertIn(
                str(self.paths(self.build)["sched-flow-smt-replay"]),
                smt_receipt["development_argv"],
            )
            self.assertFalse(smt_receipt["authorizes_run"])
            qualified_fixture = command("preflight", *args)
            self.assertEqual(qualified_fixture.returncode, 2, qualified_fixture.stderr)
            self.assertEqual(
                set(json.loads(qualified_fixture.stdout)["missing"]),
                {"quiet_slot", "contrast", "cohort"},
            )

    def test_swapped_elf_roles_are_rejected_after_repinning(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            paths = self.copy_fixture(directory)
            shutil.copy2(
                self.build / "io-workloads/sched-flow-io-workloads",
                paths["sched-flow-scan"],
            )
            shutil.copy2(
                self.build / "scan/sched-flow-scan", paths["sched-flow-io-workloads"]
            )
            self.assert_rejected(
                paths, "ELF adapter role or build binding differs", directory
            )

    def test_wrong_elf_machine_and_library_role_are_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            paths = self.copy_fixture(directory)
            scan = paths["sched-flow-scan"]
            original = scan.read_bytes()
            scan.write_bytes(original[:18] + b"\xb7\x00" + original[20:])
            self.assert_rejected(paths, "ELF architecture", directory)
            scan.write_bytes(original)
            paths["liburing"] = paths["libm.so.6"]
            self.assert_rejected(paths, "ELF library role differs: liburing", directory)
            copy = directory / "liburing.so.2"
            shutil.copyfile(Path("/usr/lib/liburing.so.2"), copy)
            paths["liburing"] = copy
            self.assert_rejected(
                paths, "library pin does not match the named loader", directory
            )

    def test_modified_manifests_and_structured_build_receipt_are_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            paths = self.copy_fixture(directory)
            mutations = (
                (
                    "features.json",
                    lambda doc: doc["linux_liburing"].update(installed_provider=False),
                    "installed features.json disagrees",
                ),
                (
                    "toolchain.json",
                    lambda doc: doc["target_abi"].update(pointer_bytes=4),
                    "installed toolchain.json disagrees",
                ),
                (
                    "build-record",
                    lambda doc: doc["source"].update(archive_sha256="0" * 64),
                    "build record differs from actual clean source",
                ),
            )
            for role, change, reason in mutations:
                with self.subTest(role=role):
                    path = paths[role]
                    original = path.read_bytes()
                    modified = json.loads(original)
                    change(modified)
                    path.write_text(json.dumps(modified))
                    self.assert_rejected(paths, reason, directory)
                    path.write_bytes(original)
            paths["build-record"].write_text("this is not a structured build record\n")
            self.assert_rejected(
                paths, "invalid JSON in structured build record", directory
            )
