"""Deterministic block tests for the normal paired-score entry point."""

import hashlib
import json
import runpy
import subprocess
import sys
import tempfile
import unittest
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace

CLI = Path(__file__).with_name("paired-score") / "score.py"
sys.path.insert(0, str(CLI.parent))

from whole_arm_descriptor import canonical_bytes, commitment, describe
from whole_arms import ArmEvidence, block_seeds
from captures import adapt
from native_blocks import ADAPTERS, CPU_CASES, prepare
from sample_design import PRESSURE, geometry


def fixture(
    directory,
    *,
    latency=8001,
    count=5000,
    side_change=None,
    repeats=6,
    reserves=0,
    mixed=False,
    vary=True,
    ledger_change=None,
):
    settings = {"cpus": [0]}
    arms = {
        "fixed": {
            "binary_sha256": None,
            "requested": "base",
            "effective": {"policy": "base"},
        },
        "candidate": {
            "binary_sha256": None,
            "requested": "test",
            "effective": {"policy": "test"},
        },
    }
    plan = dict(
        format="paired-score-plan-v1",
        case="boundary",
        load="nominal",
        adapter="synthetic-blocks",
        classes=["work", "background"] if mixed else ["work"],
        offers_per_class=(
            {"work": count, "background": count} if mixed else {"work": count * 2}
        ),
        drain_budget_ns=50,
        capacity_bytes=120,
        progress_budget_ns=(
            {"work": 51_000, "background": 51_000} if mixed else {"work": 51_000}
        ),
        settings=settings,
        contrast={"field": "policy", "fixed": "base", "candidate": "test"},
        objective={"kind": "guardrails", "targets": []},
        absolute={},
        primary=[],
        reserve=[],
    )
    index = dict(format="paired-score-receipts-v1", pairs={})
    for pair in range(repeats + reserves):
        order = "candidate-first" if pair % 2 else "fixed-first"
        seeds = list(block_seeds(pair, pair, 2))
        slot = {"id": f"p{pair}", "seed": seeds[0], "order": order}
        ledgers = [
            dict(
                format="paired-score-synthetic-ledger-v1",
                seed=seeds[block],
                window_ns=50_000,
                offers=[
                    dict(
                        id=j,
                        kind="background" if mixed and j % 2 else "work",
                        offer_ns=(4 * pair if vary else 0) + block,
                        deadline_ns=40_000,
                    )
                    for j in range(count)
                ],
            )
            for block in range(2)
        ]
        if ledger_change is not None:
            for block, ledger in enumerate(ledgers):
                ledger_change(ledger, pair, block)
        descriptor = describe(
            adapter=plan["adapter"],
            case=plan["case"],
            load=plan["load"],
            pair=pair,
            order=order,
            master=pair,
            geometry={
                "fixture": "synthetic",
                "blocks": 2,
                "cutoff_ns": 50_000,
                "offers_per_block": count,
                "cache": None,
                "working_set": None,
                "target_llc_bytes": None,
                "elements": None,
            },
            controls=settings,
            build=None,
            arms=arms,
            ledgers=ledgers,
        )
        slot.update(ledger_sha256=commitment(descriptor), arm_descriptor=descriptor)
        plan["primary" if pair < repeats else "reserve"].append(slot)
        receipt = {"order": order}
        for side, arm in enumerate(("fixed", "candidate"), start=1):
            payload = bytearray()
            clock = 10 + 20 * pair + (side if pair % 2 == 0 else 3 - side) * 4
            for block, ledger in enumerate(ledgers):
                start = (4 * pair if vary else 0) + block
                delay = latency if arm == "candidate" else 8001
                raw = dict(
                    format="paired-score-synthetic-capture-v1",
                    trace_sha256=commitment(ledger),
                    arm=arms[arm]["effective"],
                    settings=settings,
                    lost_records=0,
                    drain_end_ns=50_000,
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
                        rss_baseline_bytes=20,
                        rss_peak_bytes=100,
                    ),
                    events=[
                        dict(
                            id=j,
                            submit_ns=start,
                            accept_ns=start,
                            terminal_ns=start + delay,
                            retire_ns=start + delay + 1,
                            outcome="success",
                        )
                        for j in range(count)
                    ],
                )
                record = dict(
                    fixture="synthetic",
                    load="nominal",
                    pair=pair,
                    arm=arm,
                    order=order.split("-")[:1]
                    + (["fixed"] if pair % 2 else ["candidate"]),
                    block=block,
                    seed=seeds[block],
                    ledger=ledger,
                    ledger_sha256=commitment(ledger),
                    started_monotonic_ns=clock + block,
                    finished_monotonic_ns=clock + block + 1,
                    raw=raw,
                    status="captured",
                )
                if side_change is not None:
                    record = deepcopy(record)
                    if side_change(record) is False:
                        continue
                payload += canonical_bytes(record) + b"\n"
            file = directory / f"{slot['id']}.{arm}.ndjson"
            file.write_bytes(payload)
            receipt[arm] = {
                "path": file.name,
                "sha256": hashlib.sha256(payload).hexdigest(),
            }
        index["pairs"][slot["id"]] = receipt
    plan_bytes = canonical_bytes(plan)
    index["plan_sha256"] = hashlib.sha256(plan_bytes).hexdigest()
    (directory / "plan.json").write_bytes(plan_bytes)
    (directory / "receipts.json").write_bytes(canonical_bytes(index))
    return plan, index


class WholeArmTests(unittest.TestCase):
    def run_case(self, **options):
        with tempfile.TemporaryDirectory() as path:
            directory = Path(path)
            fixture(directory, **options)
            result = subprocess.run(
                [sys.executable, "-B", str(CLI), "plan.json", "receipts.json"],
                cwd=directory,
                text=True,
                capture_output=True,
            )
            self.assertIn(result.returncode, (0, 1, 3), result.stderr)
            return result.returncode, json.loads(result.stdout)

    def test_exact_floor_across_blocks_and_not_across_pairs(self):
        code, result = self.run_case()
        self.assertEqual(code, 0)
        self.assertEqual(result["release_status"], "inconclusive")
        self.assertEqual(result["comparisons"]["work"]["p99"]["interval"], [1, 1])
        code, result = self.run_case(count=4999)
        self.assertEqual(code, 3)
        self.assertEqual(result["comparisons"]["work"]["p99"]["observed_pairs"], 0)

    def test_non_bucket_aligned_latency_decision_matches_reference(self):
        # 8402 / 8001 exceeds 1.05, while the nearby bucket can cover both.
        code, result = self.run_case(latency=8402)
        self.assertEqual(code, 1)
        self.assertEqual(
            result["comparisons"]["work"]["p99"]["interval"], [8402 / 8001] * 2
        )

    def test_pressure_labels_and_reordered_effective_blocks(self):
        def pressure_ledgers(seeds):
            return [
                dict(
                    seed=seed,
                    cutoff_ns=9,
                    offers=[dict(id=0, kind="demand", unit=0, offer_ns=0)],
                )
                for seed in seeds
            ]

        common = dict(
            adapter="native-blocks",
            case="memory",
            load="nominal",
            pair=0,
            order="fixed-first",
            master=10,
            geometry={"fixture": "memory", "blocks": 2},
            controls={},
            build={},
            arms={},
        )
        first = describe(**common, ledgers=pressure_ledgers([10, 11]))
        second = describe(**common, ledgers=pressure_ledgers([21, 20]))
        self.assertNotEqual(commitment(first), commitment(second))
        self.assertEqual(
            first["effective_work_sha256"], second["effective_work_sha256"]
        )

    def test_class_support_cannot_be_pooled(self):
        code, result = self.run_case(mixed=True)
        self.assertEqual(code, 3)
        for kind in ("work", "background"):
            self.assertEqual(result["comparisons"][kind]["p99"]["observed_pairs"], 0)
            arm = result["primary"][0]["arms"]["fixed"]
            self.assertEqual(
                arm["audit"]["classes"][kind]["exact_timing"]["offer_to_completion_ns"][
                    "n"
                ],
                5000,
            )
            self.assertEqual(
                arm["metric_observations"][kind]["p99"], "insufficient-population"
            )
            self.assertEqual(
                arm["metric_observations"][kind]["incremental_peak_rss_bytes"],
                "missing",
            )

    def test_loss_reserve_and_incomplete_resource_never_replace_each_other(self):
        def mutate(record):
            if record["arm"] != "candidate" or record["block"] != 1:
                return
            if record["pair"] == 0:
                record["raw"]["lost_records"] = 1
                record["status"] = "trace-loss"
            if record["pair"] == 1:
                record["raw"]["resources"].pop("rss_peak_bytes")

        code, result = self.run_case(count=2, reserves=2, side_change=mutate)
        self.assertEqual(code, 3)
        self.assertEqual(result["selected"], ["p6", "p1", "p2", "p3", "p4", "p5"])
        self.assertEqual(result["reserve"][0]["replaces"], "p0")
        self.assertEqual(result["primary"][0]["arms"]["candidate"]["lost_records"], 1)
        self.assertEqual(
            result["comparisons"]["@run"]["incremental_peak_rss_bytes"][
                "observed_pairs"
            ],
            5,
        )
        self.assertNotIn("replaces", result["reserve"][1])

    def test_unmatched_later_ledger_is_not_a_replaceable_timing_failure(self):
        def mutate(record):
            if record["pair"] == 0 and record["block"] == 1:
                record["ledger"]["offers"][0]["deadline_ns"] -= 1
                record["ledger_sha256"] = commitment(record["ledger"])
                record["raw"]["trace_sha256"] = record["ledger_sha256"]

        code, result = self.run_case(count=2, reserves=2, side_change=mutate)
        self.assertEqual(code, 3)
        pair = result["primary"][0]
        self.assertEqual(pair["status"], "invalid")
        self.assertIn(
            "whole-arm ledger sequence differs from the frozen descriptor",
            pair["reasons"],
        )
        self.assertNotIn("replaces", result["reserve"][0])

    def test_drain_completion_remains_outside_cutoff(self):
        def mutate(record):
            if (
                record["pair"] == 0
                and record["arm"] == "candidate"
                and record["block"] == 1
            ):
                record["raw"]["events"][0].update(terminal_ns=50_001, retire_ns=50_002)
                record["raw"]["drain_end_ns"] = 50_002

        code, result = self.run_case(count=2, side_change=mutate)
        self.assertEqual(code, 3)
        arm = result["primary"][0]["arms"]["candidate"]
        counts = arm["audit"]["classes"]["work"]
        self.assertEqual(
            (counts["completed"], counts["unfinished"], counts["settled_in_drain"]),
            (3, 1, 1),
        )
        self.assertEqual(counts["deadline_failures"], 1)
        self.assertEqual(arm["drain"]["drain_max"], 2)

    def test_distinct_labels_for_identical_work_excluded(self):
        code, result = self.run_case(count=2, vary=False)
        self.assertEqual(code, 3)
        self.assertEqual(
            result["comparisons"]["work"]["throughput"]["observed_pairs"], 0
        )
        self.assertEqual(
            {pair["independence"] for pair in result["primary"]}, {"unsupported"}
        )

    def test_partial_arm_has_no_effect_and_cannot_trigger_reserve(self):
        def drop_last(record):
            return (record["pair"], record["arm"], record["block"]) != (0, "fixed", 1)

        code, result = self.run_case(count=2, reserves=2, side_change=drop_last)
        self.assertEqual(code, 3)
        first = result["primary"][0]
        self.assertEqual(first["status"], "invalid")
        self.assertIn("incomplete sample block stream", first["reasons"])
        self.assertEqual(first["arms"]["fixed"]["blocks_read"], 1)
        self.assertNotIn("replaces", result["reserve"][0])

    def test_overlapping_pair_execution_is_not_independent(self):
        def replay_during_previous_pair(record):
            if record["pair"] == 2:
                record["started_monotonic_ns"] -= 40
                record["finished_monotonic_ns"] -= 40

        code, result = self.run_case(count=2, side_change=replay_during_previous_pair)
        self.assertEqual(code, 3)
        for index in (0, 2):
            self.assertIn(
                "pair execution intervals overlap", result["primary"][index]["reasons"]
            )

    def test_undeclared_unknown_work_is_rejected(self):
        def insert_undeclared_class(ledger, _pair, _block):
            ledger["offers"][-1]["kind"] = "unknown/work"

        code, result = self.run_case(count=2, ledger_change=insert_undeclared_class)
        self.assertEqual(code, 3)
        self.assertEqual(
            result["comparisons"]["@run"]["cpu_seconds_per_on_time"]["observed_pairs"],
            0,
        )
        for pair in result["primary"]:
            self.assertEqual(pair["status"], "invalid")
            self.assertIn("unplanned population: unknown/work", pair["reasons"])

    def test_metadata_labels_do_not_make_repeats_independent(self):
        def add_labels(ledger, pair, _block):
            ledger["display_label"] = f"pair {pair}"
            ledger["offers"][0]["display"] = {"pair": pair}

        code, result = self.run_case(count=2, vary=False, ledger_change=add_labels)
        self.assertEqual(code, 3)
        attempts = result["qualification"]["attempts"]
        self.assertEqual(
            len({entry["ordered_ledgers_sha256"] for entry in attempts}), len(attempts)
        )
        self.assertEqual(len({entry["effective_work_sha256"] for entry in attempts}), 1)
        self.assertEqual(
            result["comparisons"]["work"]["throughput"]["observed_pairs"], 0
        )

    def test_exact_ratio_boundary_passes(self):
        def set_supported_boundary(record):
            delay = 8000 if record["arm"] == "fixed" else 8400
            for event in record["raw"]["events"]:
                event["terminal_ns"] = event["submit_ns"] + delay
                event["retire_ns"] = event["terminal_ns"] + 1

        code, result = self.run_case(side_change=set_supported_boundary)
        self.assertEqual(code, 0)
        self.assertEqual(result["comparisons"]["work"]["p99"]["interval"], [1.05, 1.05])

    def test_conflicting_cutoffs_do_not_reach_independence_or_drain_scoring(self):
        def split_cutoff(record):
            ledger, raw = record["ledger"], record["raw"]
            ledger["cutoff_ns"] = ledger["window_ns"]
            ledger["window_ns"] += (record["pair"] + 1) * 1000
            raw["drain_end_ns"] = ledger["window_ns"]
            record["ledger_sha256"] = raw["trace_sha256"] = commitment(ledger)

        code, result = self.run_case(count=2, vary=False, side_change=split_cutoff)
        self.assertEqual(code, 3)
        self.assertEqual(result["hard_failures"], [])
        for pair in result["primary"]:
            self.assertEqual(pair["status"], "invalid")
            self.assertTrue(
                any(
                    "conflicting synthetic window" in reason
                    for reason in pair["reasons"]
                )
            )

    def test_descriptor_uses_the_same_cutoff_as_geometry_and_audit(self):
        with tempfile.TemporaryDirectory() as path:
            directory = Path(path)
            plan, _ = fixture(directory, count=2)
            original = plan["primary"][0]["arm_descriptor"]
            blocks = (directory / "p0.fixed.ndjson").read_bytes().splitlines()
            ledgers = [json.loads(line)["ledger"] for line in blocks]
        common = {
            key: value
            for key, value in original.items()
            if key not in {"format", "effective_work_sha256", "ledger_sequence_sha256"}
        }
        equal = [{**ledger, "cutoff_ns": 50_000} for ledger in ledgers]
        alternate = describe(**common, ledgers=equal)
        self.assertNotEqual(commitment(original), commitment(alternate))
        self.assertEqual(
            original["effective_work_sha256"], alternate["effective_work_sha256"]
        )
        different_geometry = common | {
            "geometry": common["geometry"] | {"cutoff_ns": 50_001}
        }
        longer = describe(
            **different_geometry,
            ledgers=[ledger | {"window_ns": 50_001} for ledger in ledgers],
        )
        self.assertNotEqual(
            original["effective_work_sha256"], longer["effective_work_sha256"]
        )
        for conflict in (
            ledgers[0] | {"cutoff_ns": 50_001},
            ledgers[0] | {"cutoff_ns": 50_000.0},
            ledgers[0] | {"window_ns": 50_001},
        ):
            with self.assertRaisesRegex(ValueError, "synthetic window"):
                describe(**common, ledgers=[conflict, ledgers[1]])

    def test_equal_cutoff_alias_preserves_drain_budget_boundary(self):
        def equal_cutoff(ledger, _pair, _block):
            ledger["cutoff_ns"] = ledger["window_ns"]

        for excess, expected in ((50, 0), (51, 1)):
            with self.subTest(drain_ns=excess):

                def set_drain(record):
                    if record["pair"] == 0 and record["arm"] == "candidate":
                        record["raw"]["drain_end_ns"] = (
                            record["ledger"]["window_ns"] + excess
                        )

                code, result = self.run_case(
                    ledger_change=equal_cutoff, side_change=set_drain
                )
                self.assertEqual(code, expected)
                self.assertEqual(
                    result["primary"][0]["arms"]["candidate"]["drain"]["drain_max"],
                    excess,
                )
                self.assertEqual(result["release_status"], "inconclusive")

    def test_equal_cutoff_alias_does_not_make_work_independent(self):
        def sometimes_add_alias(ledger, pair, _block):
            if pair % 2:
                ledger["cutoff_ns"] = ledger["window_ns"]

        code, result = self.run_case(
            count=2, vary=False, ledger_change=sometimes_add_alias
        )
        self.assertEqual(code, 3)
        self.assertTrue(
            all(pair["independence"] == "unsupported" for pair in result["primary"])
        )
        self.assertEqual(
            result["comparisons"]["work"]["throughput"]["observed_pairs"], 0
        )

    def test_single_capture_uses_same_window_validation(self):
        with tempfile.TemporaryDirectory() as path:
            directory = Path(path)
            fixture(directory, count=2)
            record = json.loads(
                (directory / "p0.fixed.ndjson").read_bytes().splitlines()[0]
            )
        ledger, raw = record["ledger"], record["raw"]
        cutoff = ledger["window_ns"]
        raw["drain_end_ns"] += 50
        ledger["cutoff_ns"] = raw["window_ns"] = cutoff
        raw["trace_sha256"] = commitment(ledger)
        self.assertEqual(
            adapt("synthetic", ledger, raw["trace_sha256"], raw).drain_ns, 50
        )
        for field in ("cutoff_ns", "window_ns"):
            conflicting = raw | {field: cutoff + 1}
            with self.assertRaisesRegex(ValueError, "conflicting synthetic window"):
                adapt("synthetic", ledger, raw["trace_sha256"], conflicting)
        ledger["cutoff_ns"] = cutoff + 1
        raw["trace_sha256"] = commitment(ledger)
        with self.assertRaisesRegex(ValueError, "conflicting synthetic window"):
            adapt("synthetic", ledger, raw["trace_sha256"], raw)

    def test_native_descriptor_hashes_project_actual_generator_shapes(self):
        changes = {
            "scan": ("start_index", 7),
            "chase": ("positions", [7] * 8),
            "mixed": ("positions", [7] * 8),
            "affine-chase": ("positions", [7] * 8),
            "file": ("deadline_ns", 4_000_001),
            "tcp": ("offer_ns", 1),
            "cancel": ("pattern", 1),
            "memory": ("unit", 7),
            "shutdown": ("offer_ns", 1),
        }
        for fixture, (field, value) in changes.items():
            with self.subTest(fixture=fixture):
                adapter = runpy.run_path(str(CLI.parents[1] / ADAPTERS[fixture]))
                cached = fixture in (*CPU_CASES, "scan")
                area = geometry(
                    fixture,
                    "nominal",
                    "warm" if cached else None,
                    "fits-llc" if cached else None,
                )
                args = SimpleNamespace(
                    fixture=fixture,
                    count=None if fixture in PRESSURE else 6,
                    cutoff_ns=None,
                    elements=8192,
                    deadline_ns=4_000_000,
                    load="nominal",
                    timeout_control=False,
                    no_observers=False,
                )
                ledger, _ = prepare(args, adapter, area, 42, 42)
                common = dict(
                    adapter="native-blocks",
                    case=fixture,
                    load="nominal",
                    pair=0,
                    order="fixed-first",
                    master=42,
                    geometry={"fixture": fixture, "blocks": 1},
                    controls={},
                    build={},
                    arms={},
                )
                original = describe(**common, ledgers=[ledger])
                annotated = deepcopy(ledger)
                annotated["display"] = {"unread": 1}
                annotated["offers"][0]["display"] = {"unread": 2}
                if fixture in ("scan", *CPU_CASES, "tcp", "memory", "shutdown"):
                    annotated["offers"][0]["deadline_ns"] += 1
                if fixture == "file":
                    annotated["buffer_elements"] = 1 << 25  # Not FILE geometry.
                note = describe(**common, ledgers=[annotated])
                self.assertNotEqual(commitment(original), commitment(note))
                self.assertEqual(
                    original["effective_work_sha256"], note["effective_work_sha256"]
                )
                changed = deepcopy(ledger)
                changed["offers"][0][field] = value
                different = describe(**common, ledgers=[changed])
                self.assertNotEqual(
                    original["effective_work_sha256"],
                    different["effective_work_sha256"],
                )

    def test_unclassified_shutdown_offers_make_applicable_observations_missing(self):
        arm = ArmEvidence(
            None,
            {"path": "unused", "sha256": "unused"},
            {
                "geometry": {"fixture": "shutdown", "blocks": 1},
                "arms": {"fixed": {"effective": {}}},
            },
            "fixed",
            {},
            {
                "classes": ["open/work", "sealed/work", "overlap/work"],
                "offers_per_class": {
                    "open/work": 1,
                    "sealed/work": 1,
                    "overlap/work": 0,
                },
            },
        )
        arm.losses["observed_blocks"] = 1
        arm.resources["@run"]["cpu_ns"] = 100
        arm.resource_counts["@run"]["cpu_ns"] = 1
        audit = {
            "problems": {},
            "uncaptured_offers": 0,
            "scheduled_offers": 2,
            "duration_ns": 10,
            "classes": {
                "open/work": {
                    "offered": 1,
                    "on_time": 1,
                    "deadline_failures": 0,
                    "due": 1,
                },
                "unknown/work": {"offered": 1, "on_time": 1},
            },
        }
        result = arm.report(audit)
        self.assertIn(
            "shutdown phase unavailable for some offers",
            result["nonreplaceable_reasons"],
        )
        self.assertEqual(result["audit"]["classes"]["unknown/work"]["offered"], 1)
        self.assertIsNone(result["metrics"]["@run"]["cpu_seconds_per_on_time"])
        self.assertEqual(
            result["metric_observations"]["open/work"]["rejection"], "missing"
        )
        self.assertEqual(
            result["metric_observations"]["sealed/work"]["p99"], "inapplicable"
        )
