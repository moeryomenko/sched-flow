"""Development-only checks for the native CPU workload receipt."""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


DRIVER = Path(__file__).parent / "cpu-workloads" / "cpu_workloads.py"
BINARY = os.environ.get("SCHED_FLOW_CPU_WORKLOADS_BINARY")


def command(*args):
    return subprocess.run(
        [sys.executable, "-B", str(DRIVER), *map(str, args)],
        capture_output=True,
        text=True,
        timeout=30,
    )


class CpuLedgerTest(unittest.TestCase):
    def test_mixed_ledger_has_independent_class_identity_and_reproducible_work(self):
        args = ("generate", "--workload", "mixed", "--count", 6)
        first = command(*args)
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(first.stdout, command(*args).stdout)
        offers = json.loads(first.stdout)["offers"]
        self.assertEqual([offer["id"] for offer in offers], list(range(6)))
        self.assertEqual([offer["kind"] for offer in offers], ["ts", "ves"] * 3)
        self.assertEqual(len({offer["offer_ns"] for offer in offers}), 6)

    def test_generator_rejects_empty_or_out_of_window_work(self):
        for args in (("--count", 0), ("--count", 12, "--spacing-ns", 90_000_000)):
            with self.subTest(args=args):
                result = command("generate", *args)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(result.stdout)


@unittest.skipUnless(
    BINARY, "set SCHED_FLOW_CPU_WORKLOADS_BINARY after installed build"
)
class CpuNativeTest(unittest.TestCase):
    def run_json(self, *args):
        result = command(*args)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def replay(self, trace, *args):
        return self.run_json("replay", trace, BINARY, *args)

    def test_adaptive_prefetch_is_separately_audited(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            ledger, capture = root / "probe.json", root / "adaptive.json"
            generated = command(
                "generate",
                "--count",
                96,
                "--spacing-ns",
                1_500_000,
                "--window-ns",
                160_000_000,
                "--seed",
                50501,
            )
            self.assertEqual(generated.returncode, 0, generated.stderr)
            ledger.write_text(generated.stdout)
            fixed = self.replay(ledger, "--prefetch", "next")
            self.assertNotIn("adaptive_prefetch", fixed)
            adaptive = self.replay(ledger, "--prefetch", "adaptive-next")
            self.assertEqual(fixed["work"], adaptive["work"])
            self.assertGreater(
                adaptive["adaptive_prefetch_audit"]["observed_windows"], 0
            )
            variants = adaptive["adaptive_prefetch_audit"]["dispatch_probes_by_variant"]
            self.assertGreater(sum(variants.values()), 0)
            capture.write_text(json.dumps(adaptive))
            self.assertNotEqual(command("check", ledger, capture).returncode, 0)
            verified = self.run_json(
                "check", ledger, capture, "--allow-adaptive-prefetch"
            )
            self.assertEqual(
                verified["adaptive_prefetch_audit"], adaptive["adaptive_prefetch_audit"]
            )
            adaptive["adaptive_prefetch"]["observations"][0]["samples"] = 33
            capture.write_text(json.dumps(adaptive))
            self.assertNotEqual(
                command(
                    "check", ledger, capture, "--allow-adaptive-prefetch"
                ).returncode,
                0,
            )

    def test_mixed_equal_work_and_delayed_or_missing_offers(self):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "mixed.json"
            generated = command("generate", "--workload", "mixed")
            self.assertEqual(generated.returncode, 0, generated.stderr)
            trace.write_text(generated.stdout)
            observe = self.replay(trace, "--admission", "observe")
            fixed = self.replay(trace, "--admission", "fixed")
            self.assertEqual(observe["work"], fixed["work"])
            left, right = Path(directory) / "left.json", Path(directory) / "right.json"
            left.write_text(json.dumps(observe))
            right.write_text(json.dumps(fixed))
            paired = self.run_json("compare", trace, left, right)
            self.assertTrue(paired["equal_completed_work"])
            self.assertEqual(paired["changed_mode"], "admission")
            for run in (observe, fixed):
                self.assertEqual(set(run["by_class"]), {"ts", "ves"})
                self.assertTrue(all(c["completed"] for c in run["by_class"].values()))
                self.assertEqual(run["runtime_counts"]["accepted"], 8)
                self.assertEqual(
                    run["placement"]["foreground"]["observed_migrations"], 0
                )
            delayed = self.replay(
                trace, "--pause-cpu-until-ns", 82_000_000, "--hold-after", 4
            )
            self.assertEqual(delayed["overall"]["unfinished"], 1)
            self.assertEqual(delayed["overall"]["never_submitted"], 4)
            self.assertEqual(delayed["overall"]["rejected"], 3)
            self.assertEqual(delayed["runtime_counts"]["delivered"], 1)
            self.assertFalse(delayed["capture_gate_pass"])

    def test_check_rejects_phantom_outcomes_and_requires_matching_trace_loss(self):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "trace.json"
            trace.write_text(command("generate", "--workload", "mixed").stdout)
            delayed = self.replay(
                trace, "--pause-cpu-until-ns", 82_000_000, "--hold-after", 4
            )
            accepted = delayed["events"][0]
            run = Path(directory) / "run.json"
            for index in (0, 1, 4):  # Completed after cutoff, rejected, unsubmitted.
                with self.subTest(disposition=delayed["events"][index]["status"]):
                    events = delayed["events"].copy()
                    events[index] = events[index] | {"expire_ns": 4_000_000}
                    run.write_text(json.dumps(delayed | {"events": events}))
                    result = command("check", trace, run)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertFalse(result.stdout)
            events = [
                {k: v for k, v in accepted.items() if k != "accept_ns"},
                *delayed["events"][1:],
            ]
            for lane in ("cpu", "submission"):
                run.write_text(
                    json.dumps(
                        delayed
                        | {
                            "events": events,
                            "lost_records": 1,
                            "trace_losses": delayed["trace_losses"] | {lane: 1},
                        }
                    )
                )
                if lane == "cpu":
                    rejected = command("check", trace, run)
                    self.assertNotEqual(rejected.returncode, 0)
                    self.assertFalse(rejected.stdout)
                else:
                    summary = self.run_json("check", trace, run)
                    self.assertEqual(summary["overall"]["expired"], 0)
                    self.assertEqual(summary["overall"]["unfinished"], 1)
                    self.assertEqual(
                        summary["overall"]["unfinished_age_ns"]["max"], 80_000_000
                    )
                    self.assertFalse(summary["capture_gate_pass"])

    def test_missing_or_duplicate_disposition_is_invalid(self):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "trace.json"
            trace.write_text(command("generate").stdout)
            receipt = self.replay(trace)
            run = Path(directory) / "run.json"
            for events in (receipt["events"][:-1], [receipt["events"][0]] * 8):
                run.write_text(json.dumps(receipt | {"events": events}))
                result = command("check", trace, run)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(result.stdout)

    def test_cold_and_warm_minimum_work_matches_independent_reference(self):
        order = list(range(17))
        seed = 29
        for last in range(len(order), 1, -1):
            seed = (seed * 1664525 + 1013904223) % 2**32
            swap = seed % last
            order[last - 1], order[swap] = order[swap], order[last - 1]
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "tiny.json"
            args = ("generate", "--table-elements", 17, "--chains", 1, "--hops", 1)
            generated = command(*args)
            self.assertEqual(generated.returncode, 0, generated.stderr)
            trace.write_text(generated.stdout)
            offers = json.loads(generated.stdout)["offers"]
            expected = [[order[(offer["positions"][0] + 1) % 17]] for offer in offers]
            cold = self.replay(trace, "--cache", "cold")
            warm = self.replay(trace, "--cache", "warm")
            self.assertEqual([event["actual"] for event in cold["events"]], expected)
            self.assertEqual([event["actual"] for event in warm["events"]], expected)
            self.assertEqual(cold["cache_preparation"]["prime_sum"], 0)
            self.assertGreater(warm["cache_preparation"]["prime_sum"], 0)
            self.assertTrue(
                all(event["segments"][0]["prefetch"] == 0 for event in cold["events"])
            )
            unavailable = command("replay", trace, BINARY, "--prefetch", "next")
            self.assertEqual(unavailable.returncode, 2)
            self.assertEqual(json.loads(unavailable.stdout)["status"], "unsupported")

    def test_check_and_compare_reject_contradictory_cache_preparation(self):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "trace.json"
            trace.write_text(command("generate", "--table-elements", 17).stdout)
            cold = self.replay(trace, "--cache", "cold")
            warm = self.replay(trace, "--cache", "warm")
            left = Path(directory) / "cold.json"
            right = Path(directory) / "warm.json"
            left.write_text(json.dumps(cold))
            right.write_text(json.dumps(warm))
            pair = self.run_json("compare", trace, left, right)
            self.assertEqual(pair["changed_mode"], "cache")
            self.assertTrue(pair["equal_completed_work"])
            wrong_graph = cold["work"] | {
                "graph_hash_u64": cold["work"]["graph_hash_u64"] ^ 1
            }
            left.write_text(json.dumps(cold | {"work": wrong_graph}))
            wrong = command("check", trace, left)
            self.assertNotEqual(wrong.returncode, 0)
            self.assertFalse(wrong.stdout)
            left.write_text(json.dumps(cold))
            prime = warm["cache_preparation"]["prime_sum"]
            for candidate, path, values in (
                (cold, left, ({}, {"prime_sum": prime}, {"prime_sum": False})),
                (warm, right, ({"prime_sum": prime + 1}, {"prime_sum": float(prime)})),
            ):
                for prep in values:
                    with self.subTest(cache=candidate["modes"]["cache"], prep=prep):
                        path.write_text(
                            json.dumps(candidate | {"cache_preparation": prep})
                        )
                        for args in (
                            ("check", trace, path),
                            ("compare", trace, left, right),
                        ):
                            result = command(*args)
                            self.assertNotEqual(result.returncode, 0)
                            self.assertFalse(result.stdout)
                        path.write_text(json.dumps(candidate))

    def test_unsupported_modes_and_placement_have_no_score(self):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "trace.json"
            trace.write_text(command("generate").stdout)
            for args in (
                ("--load", "throughput"),
                ("--load", "integrated-smt"),
                ("--admission", "adaptive"),
                ("--cpu", -1),
                ("--load", "sibling-ts", "--sibling-cpu", -1),
                ("--size", "exceeds-llc"),
            ):
                with self.subTest(args=args):
                    result = command("replay", trace, BINARY, *args)
                    self.assertEqual(result.returncode, 2)
                    self.assertEqual(json.loads(result.stdout)["status"], "unsupported")
                    self.assertNotIn("overall", json.loads(result.stdout))
