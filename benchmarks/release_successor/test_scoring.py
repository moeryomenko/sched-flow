import copy
import unittest

import scoring


class PhaseManifestTests(unittest.TestCase):
    def setUp(self):
        self.sha = "a" * 64
        self.v2 = {"methodology_sha256": self.sha, "spec_sha256": self.sha, "quality": {"calibration_pairs": 6}, "workloads": [
            {"family": name} for name in scoring.FAMILIES
        ]}
        self.expected = [(name, "case", "nominal") for name in scoring.FAMILIES]
        self.manifest = {
            "format": "release-calibration-manifest-v3",
            "v2_manifest_sha256": self.sha,
            "candidate_revision": "b" * 40,
            "candidate_tree": "c" * 40,
            "methodology_sha256": self.sha,
            "spec_sha256": self.sha,
            "quality": copy.deepcopy(self.v2["quality"]),
            "cells": [{"family": family, "case": case, "load": load,
                       "geometry": {"fixture": family}, "controls": {"x": 1},
                       "classes": ["foreground"], "objective": {"kind": "guardrails"},
                       "score_plan_sha256": self.sha, "evidence_schema": "release-evidence-v3"}
                      for family, case, load in self.expected],
        }

    def reasons(self):
        return scoring.validate_phase_manifest(self.manifest, self.v2, self.sha,
                                               "calibration", self.expected)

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
        qualification = {key: copy.deepcopy(cell[key]) for key in (
            "family", "case", "load", "geometry", "controls", "classes", "objective")}
        qualification.update({
            "format": "release-qualification-v3", "required_metrics": ["p99"],
            "observation_rules": {"p99": {"scope": "class", "source": "native.latency",
                                            "minimum_count": 10000}},
            "independence_rules": dict(scoring._INDEPENDENCE),
            "calibration_evidence_sha256": self.sha,
            "calibration_manifest_sha256": self.sha,
        })
        self.assertEqual(scoring.validate_qualification(qualification, cell), [])
        qualification["observation_rules"]["p99"]["minimum_count"] = True
        qualification["geometry"] = {}
        self.assertGreaterEqual(len(scoring.validate_qualification(qualification, cell)), 2)

    def test_bad_types_fail_closed(self):
        self.manifest["cells"] = [None]
        self.assertTrue(self.reasons())


if __name__ == "__main__":
    unittest.main()
