"""Run with python3 -m unittest discover -s tests/format -v."""

from argparse import Namespace
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from format_context import Snapshot, load_database
from format_toolchain import copy_verified

DRIVER = runpy.run_path(str(ROOT / "tools/format-source.py"))
FORMATTER = os.environ.get("SCHED_FLOW_TEST_FORMATTER")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Fixture(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.root = self.directory / "fixture"
        self.root.mkdir()
        self.build = self.root / "build"
        self.build.mkdir()
        self.source = self.root / "example.cpp"
        self.source.write_bytes(b"int  example(){return 1;}\n")
        self.entry = {
            "directory": str(self.build),
            "file": str(self.source),
            "arguments": ["clang++", "-std=c++23", "-c", str(self.source)],
        }
        self.write_database([self.entry])

    def write_database(self, entries, directory=None):
        database = (directory or self.build) / "compile_commands.json"
        database.write_text(json.dumps(entries), encoding="utf-8")
        return database

    def snapshot(self):
        destination = tempfile.TemporaryDirectory(dir=self.directory)
        self.addCleanup(destination.cleanup)
        return Snapshot(self.root, Path(destination.name))

    def load(self, dirs=None):
        return load_database(dirs or [self.build], self.snapshot(), [], [])


class ContextTests(Fixture):
    def test_duplicates_and_order(self):
        other = self.root / "other"
        other.mkdir()
        second = self.root / "second.cpp"
        second.write_bytes(self.source.read_bytes())
        entry = dict(
            self.entry,
            file=str(second),
            arguments=[
                "clang++",
                "-std=c++23",
                "-c",
                str(second),
            ],
        )
        self.write_database([entry, self.entry], other)
        expected = self.load([other, self.build])
        self.write_database([self.entry, entry], other)
        self.assertEqual(self.load([self.build, other]), expected)

    def test_conflicting_compile_flags(self):
        divergent = dict(self.entry, arguments=[*self.entry["arguments"], "-mno-avx"])
        self.write_database([divergent, self.entry])
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            self.load()
        self.write_database([self.entry, divergent])
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            self.load()

    def test_foreign_source_generated_header_and_response(self):
        foreign = self.directory / "foreign.hpp"
        foreign.write_text("#define VALUE 1\n")
        link = self.build / "generated.hpp"
        link.symlink_to(foreign)
        cases = [
            (dict(self.entry, file=str(foreign)), "foreign source"),
            (
                dict(
                    self.entry,
                    arguments=[*self.entry["arguments"], "-include", str(link)],
                ),
                "foreign -include",
            ),
            (
                dict(
                    self.entry, arguments=[*self.entry["arguments"], "@build/args.rsp"]
                ),
                "response files are unsupported",
            ),
        ]
        for entry, regex in cases:
            with self.subTest(regex=regex):
                self.write_database([entry])
                with self.assertRaisesRegex(ValueError, regex):
                    self.load()

    def test_snapshot_detects_mutation(self):
        generated = self.build / "generated.hpp"
        generated.write_text("#define VALUE 1\n")
        self.write_database(
            [
                dict(
                    self.entry,
                    arguments=[
                        *self.entry["arguments"],
                        "-I",
                        str(self.build),
                    ],
                )
            ]
        )
        snapshot = self.snapshot()
        load_database([self.build], snapshot, [], [])
        generated.write_text("#define VALUE 2\n")
        self.assertIn(
            b"VALUE 1", (snapshot.destination / "build/generated.hpp").read_bytes()
        )
        with self.assertRaisesRegex(ValueError, "input changed"):
            snapshot.verify()

    def test_digest_mismatch(self):
        destination = self.directory / "untrusted"
        with self.assertRaisesRegex(ValueError, "digest mismatch"):
            copy_verified(self.source, destination, "0" * 64)
        self.assertFalse(destination.exists())


class PublicationTests(Fixture):
    def test_rollback_on_second_rename_failure(self):
        second = self.root / "second.cpp"
        second.write_bytes(self.source.read_bytes())
        paths = [self.source, second]
        snapshot = self.snapshot()
        for path in paths:
            snapshot.copy(path)
        originals = {path.relative_to(self.root): path.read_bytes() for path in paths}
        results = dict.fromkeys(originals, b"int x;\n")
        saved_replace = os.replace

        def replace(old, new):
            if new == second:
                raise OSError("injected replacement failure")
            saved_replace(old, new)

        journal = self.directory / "journal.json"
        with patch("os.replace", side_effect=replace):
            with self.assertRaisesRegex(OSError, "injected"):
                DRIVER["publish"](snapshot, originals, results, journal)
        self.assertEqual(
            [path.read_bytes() for path in paths], list(originals.values())
        )
        self.assertFalse(journal.exists())
        self.assertFalse(list(self.root.glob(".sched-flow-format-*")))

    def test_concurrent_source_change(self):
        snapshot = self.snapshot()
        snapshot.copy(self.source)
        originals = {self.source.name: self.source.read_bytes()}
        self.source.write_bytes(b"int concurrent;\n")
        journal = self.directory / "journal.json"
        with self.assertRaisesRegex(ValueError, "input changed"):
            DRIVER["publish"](
                snapshot, originals, {self.source.name: b"int new;\n"}, journal
            )
        self.assertEqual(self.source.read_bytes(), b"int concurrent;\n")


@unittest.skipUnless(FORMATTER, "set SCHED_FLOW_TEST_FORMATTER to the pinned binary")
class RealFormatterTests(Fixture):
    def provision(self, root):
        for name in (".clang-wsl", ".clang-format"):
            shutil.copyfile(ROOT / name, root / name)
        tools = root / "tools"
        tools.mkdir()
        for name in (
            "format-source.py",
            "format_context.py",
            "format_toolchain.py",
            "format-toolchain.json",
        ):
            shutil.copyfile(ROOT / "tools" / name, tools / name)
        subprocess.run(["git", "init", "-q", root], check=True)
        subprocess.run(
            ["git", "-C", root, "add", "example.cpp", ".clang-format", ".clang-wsl"],
            check=True,
        )

    def invoke(self, root, mode, jobs=2, *extra):
        return subprocess.run(
            [
                sys.executable,
                "-B",
                "tools/format-source.py",
                mode,
                "example.cpp",
                "--build-dir",
                "build",
                "--formatter",
                str(Path(FORMATTER).resolve()),
                "--jobs",
                str(jobs),
                *extra,
            ],
            cwd=root,
            capture_output=True,
            timeout=120,
        )

    def assert_status(self, result, status):
        self.assertEqual(
            result.returncode, status, result.stderr.decode(errors="replace")
        )

    def test_writes_are_identical_across_checkouts_and_jobs(self):
        self.provision(self.root)
        other = self.directory / "second-checkout"
        (other / "build").mkdir(parents=True)
        shutil.copyfile(self.source, other / self.source.name)
        self.write_database(
            [
                {
                    "directory": str(other / "build"),
                    "file": str(other / self.source.name),
                    "arguments": [
                        "clang++",
                        "-std=c++23",
                        "-c",
                        str(other / self.source.name),
                    ],
                }
            ],
            other / "build",
        )
        self.provision(other)
        self.source.chmod(0o640)
        before = digest(self.source)
        self.assert_status(self.invoke(self.root, "check"), 1)
        self.assertEqual(digest(self.source), before)
        for jobs, root in ((1, self.root), (2, other), (4, self.root), (8, other)):
            self.assert_status(self.invoke(root, "write", jobs), 0)
            self.assertEqual(stat.S_IMODE(self.source.stat().st_mode), 0o640)
            if jobs > 1:
                self.assertEqual(digest(root / self.source.name), formatted)
            formatted = digest(self.source)
        self.assertNotEqual(formatted, before)
        self.assert_status(self.invoke(self.root, "check"), 0)

    def test_parse_failure_even_with_local_opt_in(self):
        self.provision(self.root)
        self.source.write_bytes(b"int x = ;\n")
        before = digest(self.source)
        for options in ((), ("--allow-wsl-only",)):
            result = self.invoke(self.root, "write", 2, *options)
            self.assert_status(result, 2)
            self.assertIn(b"frontend rejected input", result.stderr)
            self.assertEqual(digest(self.source), before)

    def test_protected_region_fails_strict_and_reports_explicit_fallback(self):
        self.provision(self.root)
        protected = b"void f(int x){\n // wsl-off\n x   ++;\n // wsl-on\n}\n"
        self.source.write_bytes(protected)
        strict = self.invoke(self.root, "write")
        self.assert_status(strict, 2)
        self.assertIn(b"touches protected source", strict.stderr)
        self.assertEqual(self.source.read_bytes(), protected)
        fallback = self.invoke(self.root, "write", 2, "--allow-wsl-only")
        self.assert_status(fallback, 0)
        self.assertIn(b"using WSL-only", fallback.stderr)
        self.assertIn(b"local fallback enabled", fallback.stdout)
        self.assertEqual(self.source.read_bytes(), protected)

    def test_header_context_with_generated_header_and_macro(self):
        self.provision(self.root)
        (self.build / "generated.hpp").write_text("#define GENERATED 42\n")
        header = self.root / "example.hpp"
        header.write_bytes(
            b'#include "build/generated.hpp"\nint  example(){return GENERATED;}\n'
        )
        subprocess.run(["git", "-C", self.root, "add", "example.hpp"], check=True)
        self.source.write_bytes(
            b'#include "example.hpp"\nstatic_assert(FEATURE == 1);\n'
        )
        self.write_database(
            [
                dict(
                    self.entry,
                    arguments=[
                        *self.entry["arguments"],
                        "-DFEATURE=1",
                        "-I",
                        str(self.build),
                    ],
                )
            ]
        )
        result = self.invoke(self.root, "write")
        self.assert_status(result, 0)
        self.assert_status(self.invoke(self.root, "check"), 0)
        self.assertEqual(
            header.read_bytes(),
            b'#include "build/generated.hpp"\nint  example(){return GENERATED;}\n',
        )


class CoordinationTests(Fixture):
    def test_same_worktree_blocks_and_another_remains_available(self):
        for root in (self.root, self.build):
            subprocess.run(["git", "init", "-q", root], check=True)

        worker = """
import fcntl
import runpy
import sys
from pathlib import Path

sys.path.insert(0, sys.argv[1])
driver = runpy.run_path(str(Path(sys.argv[1]) / 'format-source.py'))
flock = fcntl.flock

def observe(fd, operation):
    try:
        flock(fd, operation | fcntl.LOCK_NB)
    except BlockingIOError:
        print('blocked', flush=True)
        flock(fd, operation)

fcntl.flock = observe
with driver['worktree_lock'](Path(sys.argv[2])):
    print('acquired', flush=True)
"""
        import selectors

        with DRIVER["worktree_lock"](self.root):
            with subprocess.Popen(
                [
                    sys.executable,
                    "-B",
                    "-c",
                    worker,
                    str(ROOT / "tools"),
                    str(self.root),
                ],
                stdout=subprocess.PIPE,
                text=True,
            ) as waiting:
                try:
                    with selectors.DefaultSelector() as selector:
                        selector.register(waiting.stdout, selectors.EVENT_READ)
                        self.assertTrue(selector.select(timeout=10))
                    self.assertEqual(waiting.stdout.readline(), "blocked\n")
                    other = subprocess.run(
                        [
                            sys.executable,
                            "-B",
                            "-c",
                            worker,
                            str(ROOT / "tools"),
                            str(self.build),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=10,
                        check=True,
                    )
                    self.assertEqual(other.stdout, "acquired\n")
                finally:
                    waiting.terminate()
                    waiting.wait(timeout=10)

    def test_signalled_and_timed_out_formatter(self):
        import signal

        for script, expected in (
            (
                "import os; os.kill(os.getpid(), 15)",
                f"formatter exit {-signal.SIGTERM}".encode(),
            ),
            ("import signal; signal.pause()", b"formatter timed out"),
        ):
            with self.subTest(script=script):
                result, diagnostic = DRIVER["run_formatter"](
                    [sys.executable, "-c", script],
                    Path("example.cpp"),
                    ([], []),
                    b"",
                    Namespace(timeout=1, allow_wsl_only=False),
                )
                self.assertIsNone(result)
                self.assertIn(expected, diagnostic)
