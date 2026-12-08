import os
import json
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "paired-score"))
import research
import research_baseline


class ResearchTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)

    def test_same_inode_excludes_other_openers_and_releases(self):
        path = self.directory / "host.lock"
        with research.measurement_lock(path) as first:
            with self.assertRaises(BlockingIOError):
                with research.measurement_lock(path):
                    self.fail("contended lock acquired")
        with research.measurement_lock(path) as second:
            self.assertEqual(first, second)

    def test_waiting_acquires_same_lock_after_release(self):
        path = self.directory / "host-await.lock"
        ready, release = threading.Event(), threading.Event()
        holder_identity = []

        def hold():
            with research.measurement_lock(path) as held:
                holder_identity.append(held)
                ready.set()
                release.wait(5)

        thread = threading.Thread(target=hold)
        thread.start()
        self.addCleanup(thread.join)
        self.assertTrue(ready.wait(5))
        with self.assertRaises(BlockingIOError):
            with research.measurement_lock(path, timeout=0.01):
                self.fail("contended lock acquired before release")
        with patch("research.time.sleep", side_effect=lambda _: release.set()):
            with research.measurement_lock(path, timeout=2) as acquired:
                self.assertEqual(acquired, holder_identity[0])

    def test_prefetch_generator_reserves_independent_seed_blocks(self):
        baseline = Path(research.__file__).with_name("research_baseline.py")
        blocks = []
        for seed in (43000, 43017):
            output = self.directory / str(seed)
            subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(baseline),
                    sys.executable,
                    str(output),
                    "--compiler-record",
                    __file__,
                    "--seed-base",
                    str(seed),
                ],
                capture_output=True,
                check=True,
                timeout=10,
            )
            config = json.loads((output / "config.json").read_text())
            plan = json.loads((output / "plan.json").read_text())
            self.assertEqual(config["calibration"]["seed"], seed)
            self.assertEqual(
                [slot["seed"] for slot in plan["primary"]],
                list(range(seed + 1, seed + 17)),
            )
            blocks.append(set(item["seed"] for item in plan["primary"]))
        self.assertTrue(blocks[0].isdisjoint(blocks[1]))

    def test_adaptive_prefetch_design_is_explicit_and_scoped(self):
        baseline = Path(research.__file__).with_name("research_baseline.py")
        output = self.directory / "adaptive"
        subprocess.run(
            [
                sys.executable,
                "-B",
                str(baseline),
                sys.executable,
                str(output),
                "--compiler-record",
                __file__,
                "--seed-base",
                "44000",
                "--adaptive-prefetch",
            ],
            capture_output=True,
            check=True,
            timeout=10,
        )
        config = json.loads((output / "config.json").read_text())
        plan = json.loads((output / "plan.json").read_text())
        self.assertEqual(config["research_profile"], "adaptive-prefetch-v1")
        self.assertEqual(config["arms"]["fixed"]["options"][-1], "next")
        self.assertEqual(config["arms"]["candidate"]["options"][-1], "adaptive-next")
        self.assertEqual(plan["offers_per_class"], {"ts": 64, "ves": 64})
        research.validate_research_adaptive(plan)
        report = research.score(
            plan,
            {"format": "paired-score-receipts-v1", "pairs": {}},
            output,
            research_adaptive=True,
        )
        self.assertEqual(report["status"], "inconclusive")
        self.assertEqual(report["release_status"], "inconclusive")
        self.assertEqual(report["research_profile"], "adaptive-prefetch-v1")
        with self.assertRaisesRegex(ValueError, "requires next versus adaptive-next"):
            research.validate_research_adaptive(
                plan | {"contrast": plan["contrast"] | {"fixed": "demand"}}
            )

    def test_prefetch_interference_freezes_same_sibling_shape_in_both_arms(self):
        output = self.directory / "sibling"
        topology = {
            "foreground_cpu": 0,
            "producer_cpu": 1,
            "sibling_cpu": 8,
            "llc": {"bytes": 32768},
        }
        with (
            patch.object(
                research_baseline.CPU, "topology", return_value=topology
            ) as bind_cpu,
            patch.object(
                sys,
                "argv",
                [
                    "research_baseline.py",
                    sys.executable,
                    str(output),
                    "--compiler-record",
                    __file__,
                    "--seed-base",
                    "44030",
                    "--adaptive-prefetch",
                    "--sibling-load",
                    "--sibling-cpu",
                    "8",
                    "--table-elements",
                    "16384",
                ],
            ),
            redirect_stdout(StringIO()),
        ):
            research_baseline.main()
        bind_cpu.assert_called_once_with(None, None, 8, True)
        config = json.loads((output / "config.json").read_text())
        plan = json.loads((output / "plan.json").read_text())
        self.assertEqual(plan["settings"]["threads"]["external_sibling"], 1)
        self.assertEqual(plan["settings"]["invariant_modes"]["load"], "sibling-ts")
        self.assertEqual(plan["settings"]["controls"]["size"], "exceeds-llc")
        self.assertEqual(plan["settings"]["work"]["table_bytes"], 65536)
        fixed, candidate = [
            config["arms"][role]["options"] for role in ("fixed", "candidate")
        ]
        self.assertEqual(fixed[:-1], candidate[:-1])
        self.assertIn("sibling-ts", fixed)
        self.assertIn("exceeds-llc", fixed)

    def test_symlink_cannot_substitute_lock_file(self):
        target = self.directory / "target"
        target.touch()
        linked = self.directory / "linked"
        linked.symlink_to(target)
        with self.assertRaises(OSError):
            with research.measurement_lock(linked):
                self.fail("symlink lock acquired")

    def test_timeout_keeps_stdout_and_reaps_child(self):
        stdout, stderr = (self.directory / name for name in ("stdout", "stderr"))
        with self.assertRaises(subprocess.TimeoutExpired):
            research.launch(
                [
                    sys.executable,
                    "-u",
                    "-c",
                    "import os,time; print(os.getpid()); time.sleep(20)",
                ],
                stdout,
                stderr,
                1,
            )
        child = int(stdout.read_text())
        with self.assertRaises(ProcessLookupError):
            os.kill(child, 0)
        self.assertTrue(stderr.exists())

    def test_independent_pin_detects_modified_artifact(self):
        artifact = self.directory / "artifact"
        artifact.write_bytes(b"first")
        digest = research.file_digest(artifact)
        self.assertEqual(research.bind(artifact, digest), artifact)
        artifact.write_bytes(b"second")
        with self.assertRaisesRegex(ValueError, "artifact digest differs"):
            research.bind(artifact, digest)
        with self.assertRaisesRegex(ValueError, "artifact digest differs"):
            research.read_pinned(artifact, digest)

    def test_controller_sigterm_cleans_process_group_and_releases_lock(self):
        helper = """
import signal, sys
from pathlib import Path
from research import interrupt, launch, measurement_lock
directory = Path(sys.argv[1])
signal.signal(signal.SIGTERM, interrupt)
try:
    with measurement_lock(directory / "lock"):
        launch(
            [sys.executable, "-u", "-c",
             "import os,time; pid=os.fork(); "
             "print(os.getpid(), flush=True) if pid == 0 else None; time.sleep(20)"],
            directory / "stdout", directory / "stderr", 20,
        )
except InterruptedError:
    sys.exit(12)
"""
        with subprocess.Popen(
            [sys.executable, "-B", "-c", helper, str(self.directory)],
            cwd=Path(research.__file__).parent,
        ) as controller:
            stdout = self.directory / "stdout"
            deadline = time.monotonic() + 5
            while not (stdout.exists() and stdout.stat().st_size):
                if time.monotonic() >= deadline or controller.poll() is not None:
                    controller.kill()
                    self.fail("controller did not start subprocess group")
                time.sleep(0.01)
            descendant = int(stdout.read_text())
            with self.assertRaises(BlockingIOError):
                with research.measurement_lock(self.directory / "lock"):
                    self.fail("controller did not keep lock during execution")
            controller.terminate()
            self.assertEqual(controller.wait(timeout=5), 12)
            with research.measurement_lock(self.directory / "lock"):
                proc = Path(f"/proc/{descendant}/stat")
                try:
                    state = proc.read_text().split(") ", 1)[1][0]
                except FileNotFoundError:
                    pass
                else:
                    self.assertIn(state, ("Z", "X"))

    def test_sigterm_before_spawn_returns_is_drained_under_lock(self):
        spawn = subprocess.Popen
        lock = self.directory / "lock"
        children = []

        def interrupt_after_spawn(*args, **kwargs):
            child = spawn(*args, **kwargs)
            children.append(child)
            os.kill(os.getpid(), signal.SIGTERM)
            return child

        def cleanup():
            for child in children:
                if child.poll() is None:
                    child.kill()
                    child.wait()

        self.addCleanup(cleanup)
        previous = signal.signal(signal.SIGTERM, research.interrupt)
        self.addCleanup(signal.signal, signal.SIGTERM, previous)
        with research.measurement_lock(lock):
            with patch.object(research.subprocess, "Popen", interrupt_after_spawn):
                with self.assertRaises(InterruptedError):
                    research.launch(
                        [sys.executable, "-c", "import time; time.sleep(20)"],
                        self.directory / "stdout",
                        self.directory / "stderr",
                        20,
                    )
            self.assertEqual(children[0].returncode, -signal.SIGKILL)
        with research.measurement_lock(lock):
            self.assertEqual(len(children), 1)

    def test_relabelled_cohort_cannot_reuse_same_seed(self):
        from types import SimpleNamespace

        ledger = research.CPU.generate(
            SimpleNamespace(**research.CPU.DEFAULTS, workload="mixed")
        )
        raw = research.encode(ledger)
        (self.directory / "ledger").write_bytes(raw)
        slot = {
            "id": "calibration",
            "seed": ledger["seed"],
            "ledger_sha256": research.digest(raw),
        }
        with self.assertRaisesRegex(ValueError, "cohort input reused"):
            research.collect_ledgers(
                [slot, slot | {"id": "eval"}],
                {"calibration": "ledger", "eval": "ledger"},
                self.directory,
                self.directory,
            )

    def test_drift_rejects_pair_before_launch(self):
        evidence = {"environment": {"frozen": {"boot_id": "original"}}}
        state = (None, {}, self.directory, evidence)
        with patch.object(
            research, "stable_environment", return_value={"boot_id": "new"}
        ):
            with self.assertRaisesRegex(ValueError, "environment drift"):
                research.run_pair(
                    {"order": "fixed-first"},
                    self.directory / "ledger",
                    "measurement",
                    0,
                    state,
                )

    def test_correctness_and_missing_telemetry_reject_capture(self):
        trace = self.directory / "trace.json"
        research.write_json(trace, {"status": "inconclusive"})
        with self.assertRaisesRegex(ValueError, "native capture gate"):
            research.validated_capture(trace, "qualification", "fixed")
        trace.unlink()
        research.write_json(trace, {"status": "development", "capture_gate_pass": True})
        with self.assertRaisesRegex(ValueError, "required process telemetry"):
            research.validated_capture(trace, "measurement", "fixed")


if __name__ == "__main__":
    unittest.main()
