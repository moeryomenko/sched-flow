"""Offline tests for the matched-pair scorer; no replay binaries are started."""

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from copy import deepcopy
from fractions import Fraction
from pathlib import Path
from types import SimpleNamespace

import test_io_workloads
import test_scan

CLI = Path(__file__).with_name("paired-score") / "score.py"
sys.path.insert(0, str(CLI.parent))

from captures import (
    Capture,
    Offer,
    Observation,
    adapt,
    extreme_tails,
    fixture_module,
    summarize,
)
from score import ORDERS, arm_report, compare_metric, score


class PopulationTests(unittest.TestCase):
    def test_censoring_and_denominators(self):
        population = summarize(
            [
                (Offer("work", 0, 100), Observation(0, 1, "success", 100, 101)),
                (Offer("work", 10, 90), Observation(10, None, "rejected", 20)),
                (Offer("work", 20, 90), Observation()),
                (Offer("work", 30, 101), Observation(30, 31, "success", 101, 102)),
                (Offer("work", 40, 90), Observation(40, 41, "expired", 90, 95)),
            ],
            100,
        )
        self.assertEqual(population["offered"], 5)
        self.assertEqual(population["submitted"], 4)
        self.assertEqual(population["never_submitted"], 1)
        self.assertEqual(population["rejected"], 1)
        self.assertEqual(population["expired"], 1)
        self.assertEqual(population["completed"], 1)
        self.assertEqual(population["on_time"], 1)
        self.assertEqual(population["due"], 4)
        self.assertEqual(population["all_offer_deadline_failures"], 3)
        self.assertEqual(population["accepted_due"], 2)
        self.assertEqual(population["accepted_misses"], 1)
        self.assertEqual(population["unfinished"], 1)
        self.assertEqual(population["unfinished_age_ns"]["max"], 70)
        self.assertEqual(population["unsubmitted_age_ns"]["max"], 80)

    def test_missing_deadlines_are_not_zero_misses(self):
        population = summarize(
            [(Offer("work", 0, None), Observation(0, 1, "success", 2, 3))], 100
        )
        self.assertIsNone(population["due"])
        self.assertIsNone(population["on_time"])
        self.assertEqual(population["completed"], 1)

    def test_tail_floor_applies_to_each_population(self):
        rows = [(Offer("work", 0, 100), Observation(0, 1, "success", 10))] * 10_000
        self.assertIsNone(summarize(rows[:-1], 100)["offer_to_completion_ns"]["p99"])
        result = summarize(rows, 100)["offer_to_completion_ns"]
        self.assertEqual(result["n"], 10_000)
        self.assertEqual(result["p99"], 10)
        self.assertIsNone(result["p99.99"])

    def test_future_offer_is_not_unsubmitted_or_negative_age(self):
        population = summarize([(Offer("work", 100, 150), Observation())], 100)
        self.assertEqual(population["offered"], 0)
        self.assertEqual(population["never_submitted"], 0)
        self.assertEqual(population["scheduled_after_cutoff"], 1)

    def test_exact_extreme_tail_floors_and_nearest_rank(self):
        self.assertIsNone(extreme_tails(range(999_999))["p99.99"])
        self.assertEqual(extreme_tails(range(1_000_000))["p99.99"], 999_899)
        self.assertIsNone(extreme_tails(range(9_999_999))["p99.999"])
        self.assertEqual(extreme_tails(range(10_000_000))["p99.999"], 9_999_899)

    def test_nearest_rank_producer_lag_and_absolute_progress_bound(self):
        # Exactly 1% above the lag limit is permitted; exactly 250 us is in
        # budget, including for the smallest declared class.
        lags = [250_001, 250_000] + [0] * 98
        capture = Capture(
            [
                (Offer("work", 0, 500_000), Observation(lag, lag, "success", lag, lag))
                for lag in lags
            ],
            1_000_000,
            0,
        )
        plan = dict(
            classes=["work"],
            drain_budget_ns=50,
            capacity_bytes=120,
            progress_budget_ns={"work": 250_001},
        )
        boundary = arm_report(capture, plan)
        self.assertEqual(boundary["quality_reasons"], [])
        self.assertEqual(boundary["hard_failures"], [])
        capture.rows[1] = (
            Offer("work", 0, 500_000),
            Observation(250_002, 250_002, "success", 250_002, 250_002),
        )
        beyond = arm_report(capture, plan)
        self.assertIn("producer-lag", beyond["quality_reasons"][0])
        self.assertIn("progress bound", beyond["hard_failures"][0])


class GuardrailTests(unittest.TestCase):
    def test_every_frozen_guardrail_at_and_beyond_its_boundary(self):
        controls = [
            ("rejection", 0, Fraction(5, 1000), Fraction(51, 10000)),
            ("deadline_failure", 0, Fraction(5, 1000), Fraction(51, 10000)),
            ("unfinished", 0, Fraction(5, 1000), Fraction(51, 10000)),
            ("oldest_age_ns", 500, 1_000_500, 1_000_501),
            ("throughput", 100, 98, 97),
            ("goodput", 100, 98, 97),
            ("cpu_seconds_per_on_time", 100, 105, 106),
            ("peak_retained_bytes", 100, 105, 106),
            ("incremental_peak_rss_bytes", 100, 105, 106),
            ("p99", 100, 105, 106),
        ]
        for metric, baseline, boundary, worse in controls:
            with self.subTest(metric=metric):
                self.assertEqual(
                    compare_metric(metric, [(baseline, boundary)] * 16)["status"],
                    "pass",
                )
                self.assertEqual(
                    compare_metric(metric, [(baseline, worse)] * 16)["status"], "fail"
                )

    def test_exact_ratio_boundary(self):
        self.assertEqual(compare_metric("p99", [(100, 105)] * 16)["status"], "pass")
        self.assertEqual(compare_metric("p99", [(100, 106)] * 16)["status"], "fail")

    def test_uncertainty_and_missing(self):
        values = [(100, 100)] * 8 + [(100, 110)] * 8
        self.assertEqual(compare_metric("p99", values)["status"], "inconclusive")
        self.assertEqual(
            compare_metric("p99", [(100, 100)] * 15 + [(100, None)])["status"],
            "inconclusive",
        )

    def test_zero_ratio_baseline_uses_only_declared_absolute_limit(self):
        values = [(0, 0)] * 16
        self.assertEqual(compare_metric("goodput", values)["status"], "inconclusive")
        self.assertEqual(
            compare_metric("goodput", values, absolute=0)["status"], "pass"
        )
        self.assertEqual(
            compare_metric("p99", [(None, 1)] * 16, absolute=10)["status"],
            "inconclusive",
        )

    def test_exact_sign_interval_and_objective(self):
        interval = compare_metric("oldest_age_ns", [(0, value) for value in range(16)])
        self.assertEqual(interval["interval"], [3, 12])
        self.assertIsNone(compare_metric("p99", [(100, 90)] * 5)["interval"])
        for metric in ("p99", "cpu_seconds_per_on_time", "peak_retained_bytes"):
            self.assertEqual(
                compare_metric(metric, [(100, 90)] * 16, objective=True)["status"],
                "pass",
            )
            self.assertEqual(
                compare_metric(metric, [(100, 91)] * 16, objective=True)["status"],
                "fail",
            )


class NativeAdapters(unittest.TestCase):
    def test_scan_validates_raw_events_and_preserves_known_resources(self):
        fixture = test_scan.NativeScorerTests()
        fixture.setUp()
        trace, run = fixture.trace, fixture.run_data
        run.update(trace_sha256="pin", summary={"completed": 100_000})
        capture = adapt("native-scan", trace, "pin", run)
        self.assertEqual(summarize(capture.rows, capture.cutoff)["completed"], 1)
        self.assertEqual(capture.resources["cpu_ns"], 10)
        self.assertNotIn("incremental_peak_rss_bytes", capture.resources)
        report = arm_report(
            capture,
            dict(
                classes=["scan"],
                drain_budget_ns=50,
                capacity_bytes=120,
                progress_budget_ns={"scan": 1_000_000},
            ),
        )
        scan = report["by_class"]["scan"]
        self.assertEqual((scan["queue_ns"]["n"], scan["queue_ns"]["max"]), (1, 2))
        self.assertEqual((scan["service_ns"]["n"], scan["service_ns"]["max"]), (1, 0))
        run["events"][2]["id"] = 1
        with self.assertRaisesRegex(ValueError, "duplicate"):
            adapt("native-scan", trace, "pin", run)

    def test_tcp_fallback_is_not_an_effective_multishot_arm(self):
        trace, run = test_io_workloads.NativeCaptureCliTests().tcp_fixture()
        run.update(ledger_sha256="pin", binary_sha256="1" * 64)
        capture = adapt("native-io", trace, "pin", run)
        self.assertEqual(capture.effective_arm, "one-shot")
        self.assertIsNone(capture.losses)
        self.assertIn("fell back", capture.limitations[0])
        self.assertEqual(summarize(capture.rows, capture.cutoff)["unfinished"], 1)
        run["fallback"] = False
        with self.assertRaisesRegex(ValueError, "fallback"):
            adapt("native-io", trace, "pin", run)

    def test_cpu_uses_observed_sibling_qualification_not_mode_name(self):
        cpu = fixture_module("cpu-workloads/cpu_workloads.py")
        trace = cpu.generate(
            SimpleNamespace(
                **(
                    cpu.DEFAULTS
                    | {
                        "workload": "chase",
                        "count": 1,
                        "table_elements": 16,
                        "chains": 1,
                        "hops": 2,
                    }
                )
            )
        )
        graph, _, endpoints = cpu.cycle_reference(
            16, trace["seed"], 64, 2, (tuple(trace["offers"][0]["positions"]),)
        )
        first = {"siblings": [0, 1], "package": 0, "core": 0}
        second = {"siblings": [2], "package": 0, "core": 1}
        run = {
            "trace_sha256": "pin",
            "accounting": "native-cpu-v1",
            "events": [{"id": 0, "kind": "ves", "status": "unsubmitted"}],
            "lost_records": 0,
            "trace_losses": dict(submission=0, io=0, cpu=0),
            "modes": dict(
                admission="observe",
                prefetch="demand",
                cache="cold",
                load="parked",
                isa="avx2",
                numerical="split",
            ),
            "topology": dict(
                foreground_core=first,
                sibling_core=first,
                producer_core=second,
                foreground_cpu=0,
                sibling_cpu=1,
                producer_cpu=2,
                effective_cpus=[0, 1, 2],
                online_cpus=[0, 1, 2],
                llc=dict(line_bytes=64, bytes=8192, shared_cpus=[0, 1, 2]),
            ),
            "placement": {
                role: dict(
                    initial_cpu=index,
                    final_cpu=index,
                    affinity_verified=True,
                    observed_migrations=0,
                    samples=2,
                )
                for index, role in enumerate(("foreground", "sibling", "producer"))
            },
            "threads": dict(
                runtime_owned=0, foreground=1, producer=1, external_sibling=1
            ),
            "controls": dict(size="fits-llc", pause_cpu_until_ns=0, hold_after=1),
            "work": dict(
                graph_hash_u64=graph,
                cycle_edges_verified=16,
                table_bytes=64,
                hops_per_chain=2,
                chains_per_offer=1,
            ),
            "cache_preparation": dict(prime_sum=0),
            "runtime_counts": dict(offered=0, accepted=0, rejected=0, delivered=0),
            "permits": dict(
                managed_limit=1,
                managed_sampled_peak=0,
                managed_after_drain=0,
                external_limit=0,
            ),
            "runtime_profile": dict(
                fixed=False,
                root_rate=None,
                root_burst=None,
                startup_root_credits=[0] * 4,
                final_root_credits=[0] * 4,
            ),
            "sibling": dict(start_ns=0, end_ns=100, cpu_ns=0, checked_hops=0),
        }
        capture = adapt("native-cpu", trace, "pin", run)
        self.assertEqual(capture.effective_arm["load"], "parked")
        self.assertFalse(capture.contrast_observed)
        self.assertIn("requested sibling condition not observed", capture.limitations)
        run["lost_records"] = run["trace_losses"]["cpu"] = 1
        self.assertFalse(adapt("native-cpu", trace, "pin", run).contrast_observed)
        run["trace_losses"].update(cpu=0, io=1)

        run["events"] = [
            dict(
                id=0,
                kind="ves",
                status="completed",
                submit_ns=0,
                decision_ns=2,
                accept_ns=1,
                ready_ns=1,
                start_ns=3,
                end_ns=3,
                terminal_ns=4,
                release_ns=5,
                delivery_ns=6,
                finish_ns=7,
                actual=list(endpoints[0]),
                expected=list(endpoints[0]),
                segments=[
                    dict(
                        eligible_ns=2,
                        dispatch_ns=3,
                        start_ns=3,
                        end_ns=3,
                        irregular=16,
                        prefetch=0,
                    )
                ],
            )
        ]
        run["runtime_counts"] = dict(offered=1, accepted=1, rejected=0, delivered=1)
        capture = adapt("native-cpu", trace, "pin", run)
        self.assertTrue(capture.contrast_observed)
        plan = dict(
            classes=["ves"],
            drain_budget_ns=100,
            capacity_bytes=120,
            progress_budget_ns={"ves": 1_000_000},
        )
        under_loss = arm_report(capture, plan)["by_class"]["ves"]
        self.assertEqual(
            (
                under_loss["segment_execution_sum_ns"]["n"],
                under_loss["segment_execution_sum_ns"]["max"],
            ),
            (1, 0),
        )
        run["lost_records"] = run["trace_losses"]["io"] = 0
        complete = arm_report(adapt("native-cpu", trace, "pin", run), plan)["by_class"][
            "ves"
        ]
        for key, value in (
            ("queue_ns", 2),
            ("stage_elapsed_ns", 0),
            ("segment_execution_sum_ns", 0),
        ):
            self.assertEqual((complete[key]["n"], complete[key]["max"]), (1, value))
        self.assertNotIn("service_ns", complete)

        adaptive = deepcopy(run)
        adaptive["modes"]["prefetch"] = "adaptive-next"
        adaptive["events"][0]["segments"][0]["prefetch"] = 16
        adaptive["adaptive_prefetch"] = {
            "schema_version": 1,
            "window_ns": 10_000_000,
            "dwell_ns": 30_000_000,
            "trial_limit_ns": 70_000_000,
            "service_regression_ns": 2000,
            "service_improvement_ns": 2000,
            "queue_growth_ns": 100_000,
            "minimum_samples": 3,
            "observations": [],
        }
        with self.assertRaisesRegex(ValueError, "CPU mode"):
            adapt("native-cpu", trace, "pin", adaptive)
        ineligible = adapt("native-cpu", trace, "pin", adaptive, research_adaptive=True)
        self.assertFalse(ineligible.contrast_observed)
        self.assertIn(
            "no observed usable controller window", " ".join(ineligible.limitations)
        )
        adaptive["adaptive_prefetch"]["observations"].append(
            {
                "observed_ns": 10_000_000,
                "windows": 1,
                "changes": 0,
                "samples": 3,
                "demand_only": False,
                "trial": False,
                "last_decision": 1,
                "service_median_ns": 100,
                "queue_median_ns": 100,
            }
        )
        eligible = adapt("native-cpu", trace, "pin", adaptive, research_adaptive=True)
        self.assertTrue(eligible.contrast_observed)
        self.assertEqual(
            eligible.native_observations["adaptive_prefetch"][
                "dispatch_probes_by_variant"
            ],
            {"next": 1, "demand": 0},
        )

        run["placement"]["foreground"]["observed_migrations"] = 1
        with self.assertRaisesRegex(ValueError, "migration"):
            adapt("native-cpu", trace, "pin", run)

        mixed = cpu.generate(
            SimpleNamespace(
                **(
                    cpu.DEFAULTS
                    | {
                        "workload": "mixed",
                        "count": 4,
                        "spacing_ns": 20,
                        "window_ns": 100,
                        "table_elements": 16,
                        "chains": 1,
                        "hops": 9,
                    }
                )
            )
        )
        graph, _, endpoints = cpu.cycle_reference(
            16,
            mixed["seed"],
            64,
            9,
            tuple(tuple(offer["positions"]) for offer in mixed["offers"]),
        )
        run["placement"]["foreground"]["observed_migrations"] = 0
        run["work"].update(graph_hash_u64=graph, hops_per_chain=9)
        run["controls"]["hold_after"] = 4
        run["runtime_counts"] = dict(offered=4, accepted=4, rejected=0, delivered=4)
        run["lost_records"] = run["trace_losses"]["cpu"] = 2
        run["events"] = []
        for index, (offer, endpoint) in enumerate(
            zip(mixed["offers"], endpoints, strict=True)
        ):
            arrival, kind = offer["offer_ns"], offer["kind"]
            duration = 2 if index == 3 else 0
            segments = []
            if index != 2:
                segments.append(
                    dict(
                        eligible_ns=arrival + 2,
                        dispatch_ns=arrival + 3,
                        start_ns=arrival + 3,
                        end_ns=arrival + 3,
                        irregular=64 if kind == "ves" else 0,
                        prefetch=0,
                    )
                )
            if duration:
                segments.append(
                    dict(
                        eligible_ns=arrival + 4,
                        dispatch_ns=arrival + 5,
                        start_ns=arrival + 5,
                        end_ns=arrival + 5 + duration,
                        irregular=64,
                        prefetch=0,
                    )
                )
            event = dict(
                id=index,
                kind=kind,
                status="completed",
                submit_ns=arrival,
                decision_ns=arrival + 2,
                accept_ns=arrival + 1,
                ready_ns=arrival + 1,
                terminal_ns=arrival + 8,
                release_ns=arrival + 9,
                delivery_ns=arrival + 10,
                finish_ns=arrival + 11,
                actual=list(endpoint),
                expected=list(endpoint),
                segments=segments,
            )
            if kind == "ts":
                event["task_permit_sampled"] = True
            if segments:
                event.update(
                    start_ns=segments[0]["start_ns"], end_ns=segments[-1]["end_ns"]
                )
            run["events"].append(event)
        summary = cpu.reconcile(mixed, run)
        self.assertFalse(summary["capture_gate_pass"])
        mixed_plan = plan | {
            "classes": ["ts", "ves"],
            "progress_budget_ns": {"ts": 100, "ves": 100},
        }
        mixed_report = arm_report(adapt("native-cpu", mixed, "pin", run), mixed_plan)
        for scope, observed in (
            (mixed_report["overall"], (2, 1, 1, 2)),
            (mixed_report["by_class"]["ts"], (1, 0, 1, 0)),
            (mixed_report["by_class"]["ves"], (1, 1, 0, 2)),
        ):
            segment = scope["segment_execution_sum_ns"]
            self.assertEqual(
                tuple(segment[key] for key in ("n", "partial", "missing", "max")),
                observed,
            )
        self.assertIn("trace lost records", mixed_report["quality_reasons"])
        self.assertEqual(run["events"][3]["end_ns"] - run["events"][3]["start_ns"], 4)

        # A present segment without its end is partial, even if it is the
        # last expected segment. Neither its prefix nor its stage is a total.
        partial = deepcopy(run)
        partial["lost_records"] = partial["trace_losses"]["cpu"] = 3
        del partial["events"][3]["segments"][-1]["end_ns"]
        del partial["events"][3]["end_ns"]
        incomplete = cpu.reconcile(mixed, partial)["by_class"]["ves"][
            "segment_execution_sum_ns"
        ]
        self.assertEqual(
            (
                incomplete["n"],
                incomplete["partial"],
                incomplete["missing"],
                incomplete["max"],
            ),
            (0, 2, 0, None),
        )

    def test_pressure_returns_do_not_become_success_or_peak_rss(self):
        pressure = fixture_module("pressure-workloads/workloads.py")
        trace = pressure.generate("memory", 2021, 1, None, False, False)
        run = {
            "trace_sha256": "pin",
            "workload": "memory",
            "events": [
                dict(id=row["id"], status="unsubmitted") for row in trace["offers"]
            ],
            "samples": [
                {"retained_bytes": 0, "reserved_bytes": 0, "process_rss_bytes": 10},
                {"retained_bytes": 1, "reserved_bytes": 1, "process_rss_bytes": 15},
            ],
            "peak_charge_bytes": 2,
            "peak_retained_bytes": 1,
            "incremental_sampled_process_rss_bytes": 5,
        }
        capture = adapt("native-pressure", trace, "pin", run)
        self.assertEqual(capture.resources["sampled_incremental_rss_bytes"], 5)
        self.assertNotIn("incremental_peak_rss_bytes", capture.resources)
        populations = summarize(
            capture.rows, capture.cutoff, success_known=capture.success_known
        )
        self.assertIsNone(populations["completed"])
        self.assertEqual(populations["scheduled_after_cutoff"], 17)

    def test_file_repeat_label_cannot_manufacture_a_contrast(self):
        io = fixture_module("io-workloads/replay.py")
        trace = io.generate("file", count=1, window_ns=100)
        run = {
            "ledger_sha256": "pin",
            "binary_sha256": "1" * 64,
            "workload": "file",
            "arm": "repeat",
            "cpu": 4,
            "backend": "managed-buffered-file-avx2",
            "runtime_backing_bytes": 4096,
            "scratch_file_bytes": 8192,
            "max_fixture_descriptors": 4,
            "max_active_flows": 1,
            "arena_capacity_bytes": 8192,
            "peak_retained_bytes": 0,
            "verified_writes": 0,
            "trace_losses": 0,
            "runtime_counts": dict(offered=0, accepted=0, rejected=0, delivered=0),
            "offers": [{"id": 0, "confirmed_bytes": 0, "error": 0}],
            "file_stages": [
                {
                    "id": 0,
                    "readback_verified": True,
                    "confirmed_read_bytes": 0,
                    "readback_ns": 125,
                }
            ],
            "runtime_trace": [],
            "shutdown_ns": 110,
            "joined_ns": 115,
            "reclaimed_ns": 120,
        }
        capture = adapt("native-io", trace, "pin", run)
        self.assertEqual(capture.effective_arm, "managed-buffered-file-avx2")
        self.assertEqual(capture.resources["sampled_peak_retained_bytes"], 0)
        self.assertNotIn("peak_retained_bytes", capture.resources)
        self.assertEqual(capture.drain_ns, 20)
        run["runtime_counts"]["offered"] = 1
        with self.assertRaisesRegex(ValueError, "accounting"):
            adapt("native-io", trace, "pin", run)


class ScoringCliTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)

    def write(self, name, data):
        raw = json.dumps(data, separators=(",", ":")).encode()
        (self.directory / name).write_bytes(raw)
        return hashlib.sha256(raw).hexdigest()

    def fixture(
        self, *, count=1, primaries=6, reserves=0, mutate=None, classes=("work",)
    ):
        kinds = [classes[i % len(classes)] for i in range(count)]
        plan = dict(
            format="paired-score-plan-v1",
            case="synthetic",
            load="test",
            adapter="synthetic",
            classes=list(classes),
            offers_per_class={kind: kinds.count(kind) for kind in classes},
            window_ns=1_000_000,
            settings={"workers": 1},
            drain_budget_ns=50,
            capacity_bytes=120,
            progress_budget_ns=dict.fromkeys(classes, 1_000_000),
            contrast={"fixed": "fifo", "candidate": "trial"},
            objective={"kind": "latency", "targets": ["work"]},
            absolute={},
            primary=[],
            reserve=[],
        )
        receipts = {"format": "paired-score-receipts-v1", "pairs": {}}
        offers = [
            dict(id=i, kind=kind, offer_ns=i, deadline_ns=i + 500_000)
            for i, kind in enumerate(kinds)
        ]
        for index in range(primaries + reserves):
            slot_id, order = str(index), ORDERS[index % 2]
            ledger = f"{slot_id}.ledger.json"
            ledger_hash = self.write(
                ledger,
                {
                    "format": "paired-score-synthetic-ledger-v1",
                    "seed": index,
                    "window_ns": plan["window_ns"],
                    "offers": offers,
                },
            )
            group = "primary" if index < primaries else "reserve"
            plan[group].append(
                dict(id=slot_id, seed=index, order=order, ledger_sha256=ledger_hash)
            )
            receipt = receipts["pairs"][slot_id] = {"ledger": ledger, "order": order}
            for arm, effective in plan["contrast"].items():
                delay = 100 if arm == "fixed" else 90
                run = dict(
                    format="paired-score-synthetic-capture-v1",
                    trace_sha256=ledger_hash,
                    arm=effective,
                    settings=plan["settings"].copy(),
                    lost_records=0,
                    drain_end_ns=plan["window_ns"] + 50,
                    outstanding_after_drain=0,
                    runtime_counts=dict(
                        offered=count,
                        accepted=count,
                        rejected=0,
                        delivered=count,
                        retired=count,
                    ),
                    resources=dict(
                        cpu_ns=100,
                        peak_retained_bytes=100,
                        peak_charge_bytes=120,
                        rss_baseline_bytes=100,
                        rss_peak_bytes=200,
                    ),
                    events=[
                        dict(
                            id=i,
                            submit_ns=i,
                            accept_ns=i + 1,
                            outcome="success",
                            terminal_ns=i + delay,
                            retire_ns=i + delay + 1,
                        )
                        for i in range(count)
                    ],
                )
                if mutate is not None:
                    mutate(index, arm, run)
                path = f"{slot_id}.{arm}.json"
                receipt[arm] = {"path": path, "sha256": self.write(path, run)}
        return plan, receipts

    def test_cli_pass_is_reproducible_and_never_release_evidence(self):
        plan, receipts = self.fixture(count=10_000)
        receipts["plan_sha256"] = self.write("plan.json", plan)
        self.write("receipts.json", receipts)
        command = [
            sys.executable,
            "-B",
            str(CLI),
            "plan.json",
            "receipts.json",
            "--plan-sha256",
            receipts["plan_sha256"],
        ]
        result = subprocess.run(
            command, cwd=self.directory, capture_output=True, check=True
        )
        repeat = subprocess.run(
            command, cwd=self.directory, capture_output=True, check=True
        )
        self.assertEqual(result.stdout, repeat.stdout)
        report = json.loads(result.stdout)
        self.assertEqual(report["status"], "pass")
        self.assertEqual(report["release_status"], "inconclusive")
        self.assertEqual(report["comparisons"]["work"]["p99"]["pairs"], 6)
        self.assertTrue(report["sources"]["plan"]["independently_pinned"])

    def test_cli_failure_and_inconclusive_exit_with_report(self):
        def mutate(index, arm, run):
            if index == 0 and arm == "candidate":
                run["drain_end_ns"] += 1

        for expected, code, mutation in (
            ("fail", 1, mutate),
            ("inconclusive", 3, None),
        ):
            with self.subTest(expected=expected):
                plan, receipts = self.fixture(mutate=mutation)
                receipts["plan_sha256"] = self.write("plan.json", plan)
                self.write("receipts.json", receipts)
                result = subprocess.run(
                    [sys.executable, "-B", str(CLI), "plan.json", "receipts.json"],
                    cwd=self.directory,
                    capture_output=True,
                )
                self.assertEqual(result.returncode, code, result.stderr)
                self.assertEqual(json.loads(result.stdout)["status"], expected)

    def test_single_capture_cli_validates_plan_and_receipt_cutoff_aliases(self):
        def capture_alias(index, arm, run):
            run["cutoff_ns"] = 1_000_000 + int(index == 0 and arm == "candidate")

        plan, receipts = self.fixture(mutate=capture_alias)
        plan["cutoff_ns"] = plan["window_ns"]
        argv = [sys.executable, "-B", str(CLI), "plan.json", "receipts.json"]
        for expected in (3, 2):
            receipts["plan_sha256"] = self.write("plan.json", plan)
            self.write("receipts.json", receipts)
            result = subprocess.run(argv, cwd=self.directory, capture_output=True)
            self.assertEqual(result.returncode, expected, result.stderr)
            if expected == 3:
                report = json.loads(result.stdout)
                self.assertEqual(report["primary"][0]["status"], "invalid")
                self.assertIn(
                    "conflicting synthetic window", report["primary"][0]["reasons"][0]
                )
                self.assertEqual(report["primary"][1]["arms"]["fixed"]["drain_ns"], 50)
                plan["cutoff_ns"] += 1
            else:
                self.assertIn(b"conflicting synthetic window", result.stderr)

    def test_class_without_population_is_not_pooled_with_foreground(self):
        plan, receipts = self.fixture()
        plan["classes"].append("background")
        plan["progress_budget_ns"]["background"] = plan["progress_budget_ns"]["work"]
        plan["offers_per_class"]["background"] = 0
        report = score(plan, receipts, self.directory)
        background = report["primary"][0]["arms"]["fixed"]["by_class"]["background"]
        self.assertEqual(background["offered"], 0)
        self.assertIsNone(background["offer_to_completion_ns"]["p99"])
        self.assertEqual(
            report["comparisons"]["background"]["p99"]["status"], "inconclusive"
        )
        self.assertEqual(
            report["comparisons"]["work"]["cpu_seconds_per_on_time"]["status"],
            "inconclusive",
        )

    def test_reserves_only_replace_invalid_pairs_of_same_order(self):
        def mutate(index, arm, run):
            if index in (0, 2) and arm == "candidate":
                run["lost_records"] = 1

        plan, receipts = self.fixture(primaries=16, reserves=2, mutate=mutate)
        report = score(plan, receipts, self.directory)
        self.assertEqual(report["reserve"][0]["replaces"], "0")
        self.assertNotIn("replaces", report["reserve"][1])
        self.assertEqual(report["primary"][2]["status"], "invalid")
        self.assertEqual(report["status"], "inconclusive")
        self.assertEqual(report["comparisons"]["work"]["goodput"]["observed_pairs"], 15)

    def test_hard_failures_survive_capture_quality_exclusion(self):
        def mutate(index, arm, run):
            if index == 0 and arm == "candidate":
                run["lost_records"] = 1
                run["drain_end_ns"] += 1
                run["resources"]["peak_charge_bytes"] += 1
                run["outstanding_after_drain"] = 1
                run["events"][0]["retire_ns"] = None
                run["runtime_counts"]["retired"] = 0

        plan, receipts = self.fixture(reserves=1, mutate=mutate)
        report = score(plan, receipts, self.directory)
        self.assertEqual(report["status"], "fail")
        self.assertEqual(len(report["hard_failures"]), 3)
        self.assertNotIn("replaces", report["reserve"][0])

    def test_exact_retention_proves_hard_violation_without_charge_peak(self):
        def mutate(index, arm, run):
            if index == 0 and arm == "candidate":
                del run["resources"]["peak_charge_bytes"]
                run["resources"]["peak_retained_bytes"] = 121

        plan, receipts = self.fixture(mutate=mutate)
        report = score(plan, receipts, self.directory)
        self.assertEqual(report["status"], "fail")
        self.assertIn("capacity", report["hard_failures"][0]["reason"])

    def test_class_peaks_bound_global_charge_without_adding_peaks(self):
        for field in ("peak_retained_bytes", "peak_charge_bytes"):
            for peak, status in ((120, "inconclusive"), (121, "fail")):
                with self.subTest(field=field, peak=peak):

                    def mutate(index, arm, run):
                        if index == 0 and arm == "candidate":
                            run["resources"] = {
                                "by_class": {
                                    "work": {field: peak},
                                    "background": {field: 100},
                                }
                            }

                    plan, receipts = self.fixture(
                        count=2, classes=("work", "background"), mutate=mutate
                    )
                    report = score(plan, receipts, self.directory)
                    candidate = report["primary"][0]["arms"]["candidate"]
                    self.assertIsNone(candidate["resources"]["peak_charge_bytes"])
                    self.assertIsNone(
                        candidate["metrics"]["@run"]["peak_retained_bytes"]
                    )
                    self.assertEqual(report["status"], status)
                    self.assertEqual(bool(report["hard_failures"]), status == "fail")

    def test_cli_absolute_threshold_preserves_exact_pinned_decimal(self):
        def mutate(index, arm, run):
            if index == 0 and arm == "fixed":
                run["resources"]["peak_retained_bytes"] = 0

        plan, receipts = self.fixture(mutate=mutate)
        plan["absolute"] = {"@run": {"peak_retained_bytes": 100}}
        raw = (
            json.dumps(plan)
            .replace(
                '"peak_retained_bytes": 100',
                '"peak_retained_bytes": 99.999999999999999',
            )
            .encode()
        )
        (self.directory / "plan.json").write_bytes(raw)
        receipts["plan_sha256"] = hashlib.sha256(raw).hexdigest()
        self.write("receipts.json", receipts)
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(CLI),
                "plan.json",
                "receipts.json",
                "--plan-sha256",
                receipts["plan_sha256"],
            ],
            cwd=self.directory,
            capture_output=True,
        )
        self.assertEqual(result.returncode, 1, result.stderr)
        metric = json.loads(result.stdout)["comparisons"]["@run"]["peak_retained_bytes"]
        self.assertEqual(metric["status"], "fail")
        self.assertEqual(
            Fraction(metric["threshold_exact"]), Fraction("99.999999999999999")
        )

    def test_malformed_ledger_and_capture_keep_observed_byte_hashes(self):
        plan, receipts = self.fixture()
        raw = b'{"a":1,"a":2}'
        (self.directory / "0.ledger.json").write_bytes(raw)
        (self.directory / "1.fixed.json").write_bytes(raw)
        report = score(plan, receipts, self.directory)
        ledger, capture = report["primary"][:2]
        observed = hashlib.sha256(raw).hexdigest()
        self.assertEqual(ledger["observed_ledger_sha256"], observed)
        self.assertNotEqual(ledger["ledger_sha256"], observed)
        self.assertEqual(capture["arms"]["fixed"]["sha256"], observed)
        self.assertNotEqual(capture["arms"]["fixed"]["expected_sha256"], observed)
        for pair in (ledger, capture):
            self.assertIn("duplicate JSON", pair["reasons"][0])

    def test_contradictions_and_missing_arms_do_not_become_measurements(self):
        def mutate(index, arm, run):
            if index == 0 and arm == "fixed":
                run["runtime_counts"]["accepted"] = 0
            if index == 1 and arm == "candidate":
                run["settings"]["workers"] = 2
            if index == 2 and arm == "fixed":
                run["resources"]["rss_peak_bytes"] = 90

        plan, receipts = self.fixture(mutate=mutate)
        del receipts["pairs"]["3"]["fixed"]
        report = score(plan, receipts, self.directory)
        for pair, reason in zip(
            report["primary"], ("counters", "settings", "RSS", "unavailable")
        ):
            self.assertEqual(pair["status"], "invalid")
            self.assertIn(reason, pair["reasons"][0])
            self.assertFalse(pair.get("replaceable"))
        self.assertEqual(report["status"], "inconclusive")
        self.assertEqual(report["comparisons"]["work"]["goodput"]["observed_pairs"], 2)

    def test_independence_and_frozen_orders_are_validated(self):
        plan, receipts = self.fixture()
        plan["primary"][1]["seed"] = plan["primary"][0]["seed"]
        with self.assertRaisesRegex(ValueError, "unique"):
            score(plan, receipts, self.directory)
        plan["primary"][1]["seed"] = 1
        plan["primary"][1]["order"] = plan["primary"][0]["order"]
        with self.assertRaisesRegex(ValueError, "alternate"):
            score(plan, receipts, self.directory)


if __name__ == "__main__":
    unittest.main()
