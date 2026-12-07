import copy
import hashlib
import json
import os
import sys
import tempfile
from pathlib import Path
import unittest

import scoring


class PhaseManifestTests(unittest.TestCase):
    def setUp(self):
        self.sha = "a" * 64
        self.v2 = {
            "methodology_sha256": self.sha,
            "spec_sha256": self.sha,
            "quality": {"calibration_pairs": 6},
            "workloads": [{"family": name} for name in scoring.FAMILIES],
        }
        self.expected = [(name, "case", "nominal") for name in scoring.FAMILIES]
        self.manifest = {
            "format": "release-calibration-manifest-v3",
            "v2_manifest_sha256": self.sha,
            "candidate_revision": "b" * 40,
            "candidate_tree": "c" * 40,
            "methodology_sha256": self.sha,
            "spec_sha256": self.sha,
            "quality": copy.deepcopy(self.v2["quality"]),
            "cells": [
                {
                    "family": family,
                    "case": case,
                    "load": load,
                    "geometry": {"fixture": family},
                    "controls": {"x": 1},
                    "classes": ["foreground"],
                    "objective": {"kind": "guardrails"},
                    "score_plan_sha256": self.sha,
                    "evidence_schema": "release-evidence-v3",
                }
                for family, case, load in self.expected
            ],
        }

    def reasons(self):
        return scoring.validate_phase_manifest(
            self.manifest, self.v2, self.sha, "calibration", self.expected
        )

    def test_complete_ordered_manifest(self):
        self.assertEqual(self.reasons(), [])

    def test_missing_and_reordered_cells(self):
        self.manifest["cells"].pop()
        self.assertTrue(self.reasons())
        self.manifest["cells"] = list(reversed(self.manifest["cells"]))
        self.assertTrue(self.reasons())

    def test_threshold_change_rejected(self):
        self.manifest["quality"]["calibration_pairs"] = 5
        self.assertTrue(self.reasons())

    def test_missing_geometry_and_schema_substitution_rejected(self):
        self.manifest["cells"][0]["geometry"] = {}
        self.manifest["cells"][1]["evidence_schema"] = "release-evidence-v2"
        self.assertGreaterEqual(len(self.reasons()), 2)

    def test_expected_matrix_must_include_all_families(self):
        self.expected.pop()
        self.manifest["cells"].pop()
        self.assertTrue(self.reasons())

    def test_qualification_bindings_and_observation_rules(self):
        cell = self.manifest["cells"][0]
        qualification = {
            key: copy.deepcopy(cell[key])
            for key in (
                "family",
                "case",
                "load",
                "geometry",
                "controls",
                "classes",
                "objective",
            )
        }
        qualification.update(
            {
                "format": "release-qualification-v3",
                "required_metrics": ["p99"],
                "observation_rules": {
                    "p99": {
                        "scope": "class",
                        "source": "native.latency",
                        "minimum_count": 10000,
                    }
                },
                "independence_rules": dict(scoring._INDEPENDENCE),
                "calibration_evidence_sha256": self.sha,
                "calibration_manifest_sha256": self.sha,
            }
        )
        self.assertEqual(scoring.validate_qualification(qualification, cell), [])
        bad_metric = copy.deepcopy(qualification)
        bad_metric["required_metrics"] = ["Bad_metric"]
        bad_metric["observation_rules"] = {
            "Bad_metric": bad_metric["observation_rules"]["p99"]
        }
        self.assertIn(
            "invalid required metrics", scoring.validate_qualification(bad_metric, cell)
        )
        qualification["observation_rules"]["p99"]["minimum_count"] = True
        qualification["geometry"] = {}
        self.assertGreaterEqual(
            len(scoring.validate_qualification(qualification, cell)), 2
        )

    def test_evidence_index_detects_order_and_path_errors(self):
        index = {
            "format": "release-evidence-index-v3",
            "manifest_sha256": self.sha,
            "entries": [{"path": "evidence/one.json", "sha256": self.sha}],
        }
        self.assertEqual(
            scoring.validate_evidence_index(index, self.sha, [self.sha]), []
        )
        index["entries"][0]["path"] = "../escape"
        self.assertTrue(scoring.validate_evidence_index(index, self.sha, [self.sha]))
        self.assertTrue(scoring.validate_evidence_index(index, self.sha, []))

    def test_evidence_attempts_bind_plan_and_receipts(self):
        cell = self.manifest["cells"][0]
        slot = {"id": "one", "order": "fixed-first", "ledger_sha256": self.sha}
        plan = {"primary": [slot], "reserve": []}
        receipts = {
            "format": "paired-score-receipts-v1",
            "plan_sha256": self.sha,
            "pairs": {"one": {"fixed": {"sha256": self.sha}}},
        }
        scope = {"independently_resolved": "example"}
        evidence = {
            "format": "release-evidence-v3",
            "family": cell["family"],
            "case": cell["case"],
            "load": cell["load"],
            "phase": "calibration",
            "score_plan_sha256": self.sha,
            "receipts_sha256": self.sha,
            "qualification_sha256": None,
            "build_receipt_sha256": self.sha,
            "manifest_sha256": self.sha,
            "artifact_scope": scope,
            "capture_scope": scope,
            "attempts": [
                {
                    "slot_id": "one",
                    "order": "fixed-first",
                    "descriptor_sha256": self.sha,
                    "fixed_sha256": self.sha,
                    "candidate_sha256": None,
                }
            ],
        }
        args = (
            evidence,
            cell,
            "calibration",
            self.sha,
            self.sha,
            self.sha,
            self.sha,
            plan,
            receipts,
            scope,
            scope,
        )
        self.assertEqual(scoring.validate_evidence(*args), [])
        evidence["attempts"][0]["fixed_sha256"] = "b" * 64
        self.assertTrue(scoring.validate_evidence(*args))

    def test_snapshot_adapter_checks_bytes_and_hides_paths(self):
        data = b"synthetic snapshot"
        digest = hashlib.sha256(data).hexdigest()
        receipts = {
            "format": "paired-score-receipts-v1",
            "pairs": {"one": {"fixed": {"path": "../../untrusted", "sha256": digest}}},
        }

        class Scorer:
            @staticmethod
            def score(plan, copied, directory):
                path = copied["pairs"]["one"]["fixed"]["path"]
                self.assertEqual(path, "capture-0")
                with (directory / path).open("rb") as stream:
                    self.assertEqual(stream.read(), data)
                return {"status": "pass", "release_status": "inconclusive"}

        plan = {"adapter": "synthetic-blocks"}
        report = scoring.score_verified_snapshots(
            Scorer, plan, receipts, {("one", "fixed"): data}
        )
        self.assertEqual(report["release_status"], "inconclusive")
        with self.assertRaises(ValueError):
            scoring.score_verified_snapshots(
                Scorer, plan, receipts, {("one", "fixed"): b"altered"}
            )
        with self.assertRaises(ValueError):
            scoring.score_verified_snapshots(Scorer, plan, receipts, {})

    def test_snapshot_adapter_runs_frozen_scorer(self):
        benchmark_dir = Path(__file__).resolve().parents[1]
        sys.path.insert(0, str(benchmark_dir))
        sys.path.insert(0, str(benchmark_dir / "paired-score"))
        try:
            import score as frozen_score
            from test_whole_arm_score import fixture

            with tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                plan, receipts = fixture(directory, count=1)
                snapshots = {
                    (slot, arm): (directory / source["path"]).read_bytes()
                    for slot, receipt in receipts["pairs"].items()
                    for arm, source in receipt.items()
                    if arm in ("fixed", "candidate")
                }
                directory_fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
                try:
                    snapshots = {
                        (slot, arm): scoring.read_capture_snapshot(
                            directory_fd,
                            source["path"],
                            source["sha256"],
                            len(snapshots[(slot, arm)]),
                        )
                        for slot, receipt in receipts["pairs"].items()
                        for arm, source in receipt.items()
                        if arm in ("fixed", "candidate")
                    }
                finally:
                    os.close(directory_fd)
                directory_fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
                try:
                    pins = {
                        (slot, arm): source["sha256"]
                        for slot, receipt in receipts["pairs"].items()
                        for arm, source in receipt.items()
                        if arm in ("fixed", "candidate")
                    }
                    spooled = scoring.score_verified_spool(
                        frozen_score,
                        plan,
                        receipts,
                        directory_fd,
                        pins,
                        max(map(len, snapshots.values())),
                        sum(map(len, snapshots.values())),
                    )
                finally:
                    os.close(directory_fd)
                actual = scoring.score_verified_snapshots(
                    frozen_score, plan, receipts, snapshots
                )
                expected = frozen_score.score(plan, receipts, directory)

                def without_paths(value):
                    if isinstance(value, dict):
                        return {
                            key: without_paths(item)
                            for key, item in value.items()
                            if key != "path"
                        }
                    if isinstance(value, list):
                        return [without_paths(item) for item in value]
                    return value

                self.assertEqual(without_paths(spooled), without_paths(expected))
                self.assertEqual(without_paths(actual), without_paths(expected))
                self.assertEqual(actual["release_status"], "inconclusive")
        finally:
            del sys.path[:2]

    def test_frozen_planner_coverage_retains_unsupported_family(self):
        benchmark_dir = Path(__file__).resolve().parents[1]
        sys.path.insert(0, str(benchmark_dir / "sample-workloads"))
        try:
            import sample_design

            v2 = json.loads((benchmark_dir / "release-manifest.json").read_bytes())
            coverage = scoring.derive_coverage(
                v2, sample_design.designs(v2["lab"]["effective_llc_bytes"])
            )
        finally:
            del sys.path[0]
        self.assertEqual(
            [row["family"] for row in coverage["families"]], list(scoring.FAMILIES)
        )
        smt = coverage["families"][3]
        self.assertEqual(smt["cells"], [])
        self.assertTrue(smt["reasons"])
        self.assertIn(("scan", "scan/cold/fits-llc", "near-knee"), coverage["cells"])
        result = scoring.aggregate_comparisons(coverage, {})
        self.assertEqual(result["comparison_status"], "inconclusive")
        self.assertEqual(result["eligibility_status"], "inconclusive")
        self.assertTrue(result["families"][3]["reasons"])

    def test_missing_planner_load_is_reported_without_dropping_cell(self):
        rows = [{"family": name, "sample_family": name} for name in scoring.FAMILIES]
        designs = {
            name: {
                "geometries": [
                    {"fixture": name, "cache": None, "working_set": None, "load": load}
                    for load in ("nominal", "near-knee", "overload")
                ]
            }
            for name in scoring.FAMILIES
        }
        designs["scan"]["geometries"].pop()
        coverage = scoring.derive_coverage({"workloads": rows}, designs)
        self.assertIn(("scan", "scan", "overload"), coverage["cells"])
        self.assertTrue(coverage["families"][0]["reasons"])

    def test_comparison_failure_survives_missing_family_and_retains_report(self):
        coverage = {
            "families": [
                {
                    "family": family,
                    "cells": (
                        [(family, "case", "nominal")]
                        if family != "saturated-smt"
                        else []
                    ),
                    "reasons": (
                        ["missing geometry"] if family == "saturated-smt" else []
                    ),
                }
                for family in scoring.FAMILIES
            ]
        }
        report = {
            "format": "paired-score-report-v1",
            "case": "case",
            "load": "nominal",
            "status": "fail",
            "release_status": "inconclusive",
            "primary": [{"id": "attempt", "reasons": ["hard failure"]}],
            "reserve": [],
        }
        result = scoring.aggregate_comparisons(
            coverage, {("scan", "case", "nominal"): report}
        )
        self.assertEqual(result["comparison_status"], "fail")
        self.assertEqual(result["eligibility_status"], "inconclusive")
        self.assertEqual(result["families"][0]["cells"][0]["report"], report)

    def test_comparison_pass_never_confers_eligibility(self):
        coverage = {
            "families": [
                {
                    "family": family,
                    "cells": [(family, "case", "nominal")],
                    "reasons": [],
                }
                for family in scoring.FAMILIES
            ]
        }
        reports = {
            (family, "case", "nominal"): {
                "format": "paired-score-report-v1",
                "case": "case",
                "load": "nominal",
                "status": "pass",
                "adapter": "synthetic-blocks",
                "release_status": "pass",
            }
            for family in scoring.FAMILIES
        }
        result = scoring.aggregate_comparisons(coverage, reports)
        self.assertEqual(result["comparison_status"], "pass")
        self.assertEqual(result["eligibility_status"], "inconclusive")
        reports[("scan", "case", "nominal")]["load"] = "wrong"
        self.assertEqual(
            scoring.aggregate_comparisons(coverage, reports)["comparison_status"],
            "inconclusive",
        )

    def test_bad_types_fail_closed(self):
        self.manifest["cells"] = [None]
        self.assertTrue(self.reasons())


if __name__ == "__main__":
    unittest.main()
