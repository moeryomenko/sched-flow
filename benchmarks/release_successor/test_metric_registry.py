import copy
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "sample-workloads"))
import score
import metric_registry as registry
import scoring


class RegistryTests(unittest.TestCase):
    def plan(self, fixture, classes):
        return {
            "adapter": "native-blocks",
            "primary": [{"arm_descriptor": {"geometry": {"fixture": fixture}}}],
            "classes": classes,
            "case": "case",
            "load": "nominal",
            "objective": {},
            "settings": {},
        }

    def derive(self, plan):
        with patch.object(score, "validate_plan"):
            return registry.derive(score, plan)

    def test_all_families_use_frozen_applicability(self):
        for fixture in scoring.FAMILIES:
            classes = (
                ["pre/work", "overlap/work", "sealed/work"]
                if fixture == "shutdown"
                else (
                    ["idle", "queued", "committed"] if fixture == "cancel" else ["work"]
                )
            )
            with self.subTest(fixture=fixture):
                entries = self.derive(self.plan(fixture, classes))
                self.assertTrue(entries)
                for entry in entries:
                    if entry["scope"] == "class":
                        key = (
                            "p99"
                            if entry["metric"] in ("p99-99", "p99-999")
                            else entry["frozen_key"]
                        )
                        self.assertTrue(
                            score.applicable(fixture, entry["population"], key)
                        )
                if fixture == "shutdown":
                    self.assertTrue(any(e["scope"] == "lifecycle-v1" for e in entries))
                    self.assertFalse(
                        any(e["population"] == "overlap/work" for e in entries)
                    )
                if fixture == "cancel":
                    self.assertTrue(
                        all(
                            e["source"] == "stop-to-payload-return"
                            for e in entries
                            if e["metric"] == "p99"
                        )
                    )

    def test_observation_floors_and_exactness(self):
        entries = self.derive(self.plan("shutdown", ["pre/work"]))
        observations = [
            dict(requirement=e, count=e["minimum_count"], exact=True, complete=True)
            for e in entries
        ]
        self.assertEqual(registry.validate_observations(entries, observations), [])
        for index, entry in enumerate(entries):
            if entry["minimum_count"]:
                bad = copy.deepcopy(observations)
                bad[index]["count"] -= 1
                self.assertTrue(registry.validate_observations(entries, bad))
        for field in ("exact", "complete"):
            bad = copy.deepcopy(observations)
            bad[0][field] = False
            self.assertTrue(registry.validate_observations(entries, bad))
        self.assertTrue(registry.validate_observations(entries, observations[:-1]))
        for field in ("scope", "source", "denominator", "minimum_count"):
            bad = copy.deepcopy(observations)
            bad[0]["requirement"][field] = "altered"
            self.assertTrue(registry.validate_observations(entries, bad))

    def test_versioned_qualification_exact_registry_and_missing_plan(self):
        plan = self.plan("scan", ["work"])
        cell = dict(
            family="scan",
            case="case",
            load="nominal",
            geometry={"fixture": "scan"},
            controls={},
            classes=["work"],
            objective={},
        )
        qual = dict(
            cell,
            format="release-qualification-v4",
            metric_registry=registry.VERSION,
            metric_requirements=self.derive(plan),
            independence_rules=dict(scoring._INDEPENDENCE),
            calibration_evidence_sha256="a" * 64,
            calibration_manifest_sha256="b" * 64,
        )
        self.assertTrue(scoring.validate_qualification(qual, cell))
        with patch.object(score, "validate_plan"):
            self.assertEqual(
                scoring.validate_qualification(qual, cell, scorer=score, plan=plan), []
            )
            for field in ("source", "scope", "denominator", "minimum_count"):
                bad = copy.deepcopy(qual)
                bad["metric_requirements"][0][field] = "wrong"
                self.assertTrue(
                    scoring.validate_qualification(bad, cell, scorer=score, plan=plan)
                )

    def test_native_counts_require_coverage_and_boundary_cpu(self):
        entries = self.derive(self.plan("scan", ["work"]))
        entries = [
            e
            for e in entries
            if e["metric"] in ("p99", "throughput", "cpu-seconds-per-on-time")
        ]
        population = {
            "offered": 1,
            "on_time": 0,
            "offers_without_deadline": 0,
            "completed": 1,
            "score_tail_population": "offer_to_completion_ns",
            "exact_timing": {"offer_to_completion_ns": {"n": 10000}},
        }
        arm = {
            "matched": True,
            "audit": {
                "uncaptured_offers": 0,
                "duration_ns": 1,
                "classes": {"work": population},
            },
            "resource_observation_blocks": {"@run": {"cpu_ns": 2}},
            "resources": {"@run": {"cpu_ns": 4}},
        }
        observations = registry.normalize_native_observations(entries, arm, 2)
        self.assertEqual(registry.validate_observations(entries, observations), [])
        cpu = next(
            o
            for o in observations
            if o["requirement"]["metric"] == "cpu-seconds-per-on-time"
        )
        self.assertEqual(cpu["count"], 0)
        from captures import UNDEFINED_DENOMINATOR

        self.assertEqual(
            score.compare_metric(
                "cpu_seconds_per_on_time", [(UNDEFINED_DENOMINATOR, 1)], absolute=2
            )["mode"],
            "maximum_absolute",
        )
        self.assertEqual(
            score.compare_metric("cpu_seconds_per_on_time", [(None, 1)], absolute=2)[
                "observed_pairs"
            ],
            0,
        )
        for mutate in (
            lambda a: a["resource_observation_blocks"]["@run"].update(cpu_ns=1),
            lambda a: a["audit"].update(uncaptured_offers=1),
            lambda a: a["audit"]["classes"]["work"].update(completed=0),
            lambda a: a["audit"]["classes"]["work"]["exact_timing"][
                "offer_to_completion_ns"
            ].update(n=9999),
        ):
            bad = copy.deepcopy(arm)
            mutate(bad)
            self.assertTrue(
                registry.validate_observations(
                    entries, registry.normalize_native_observations(entries, bad, 2)
                )
            )

    def test_missing_lifecycle_and_sampled_resources_remain_unavailable(self):
        entries = self.derive(self.plan("shutdown", ["pre/work"]))
        entries = [
            e
            for e in entries
            if e["metric"] in ("lifecycle-p99", "peak-retained-bytes")
        ]
        arm = {
            "matched": True,
            "audit": {"uncaptured_offers": 0, "classes": {"pre/work": {}}},
            "lifecycle": {},
            "resources": {"@run": {"sampled_peak_retained_bytes": 20}},
        }
        results = registry.normalize_native_observations(entries, arm, 1)
        self.assertEqual(
            len(registry.validate_observations(entries, results)), len(entries)
        )

    def test_native_population_counts_and_missing_states(self):
        entries = [
            e
            for e in self.derive(self.plan("scan", ["work"]))
            if e["metric"]
            in (
                "rejection",
                "deadline-failure",
                "unfinished",
                "oldest-age-ns",
                "goodput",
            )
        ]
        population = {
            "offered": 10,
            "rejected": 1,
            "due": 5,
            "deadline_failures": 1,
            "unfinished": 0,
            "oldest_accepted_unfinished_ns": None,
            "cutoff_admission_unknown": 0,
            "offers_without_deadline": 0,
            "completed": 5,
            "on_time": 4,
        }
        arm = {
            "matched": True,
            "audit": {
                "uncaptured_offers": 0,
                "duration_ns": 1,
                "classes": {"work": population},
            },
            "metric_observations": {
                "work": {e["frozen_key"]: "observed" for e in entries}
            },
        }
        observations = registry.normalize_native_observations(entries, arm, 1)
        self.assertEqual(registry.validate_observations(entries, observations), [])
        for change in (
            lambda p: p.update(due=0),
            lambda p: p.update(offers_without_deadline=1),
            lambda p: p.update(cutoff_admission_unknown=1),
            lambda p: p.update(unfinished=1, oldest_accepted_unfinished_ns=None),
            lambda p: p.update(rejected=11),
        ):
            bad = copy.deepcopy(arm)
            change(bad["audit"]["classes"]["work"])
            self.assertTrue(
                registry.validate_observations(
                    entries, registry.normalize_native_observations(entries, bad, 1)
                )
            )
        bad = copy.deepcopy(arm)
        bad["metric_observations"]["work"]["rejection"] = "missing"
        self.assertTrue(
            registry.validate_observations(
                entries, registry.normalize_native_observations(entries, bad, 1)
            )
        )

    def test_exact_retention_requires_every_boundary_block(self):
        entry = next(
            e
            for e in self.derive(self.plan("memory", ["work"]))
            if e["metric"] == "peak-retained-bytes"
        )
        arm = {
            "matched": True,
            "audit": {"uncaptured_offers": 0, "classes": {"work": {}}},
            "resource_observation_blocks": {"@run": {"peak_retained_bytes": 2}},
            "resources": {"@run": {"peak_retained_bytes": 0}},
        }
        self.assertEqual(
            registry.validate_observations(
                [entry], registry.normalize_native_observations([entry], arm, 2)
            ),
            [],
        )
        for changed in ({"peak_retained_bytes": 1}, {"sampled_peak_retained_bytes": 2}):
            bad = copy.deepcopy(arm)
            bad["resource_observation_blocks"]["@run"] = changed
            self.assertTrue(
                registry.validate_observations(
                    [entry], registry.normalize_native_observations([entry], bad, 2)
                )
            )
        arm["resources"]["@run"] = {"sampled_peak_retained_bytes": 123}
        self.assertTrue(
            registry.validate_observations(
                [entry], registry.normalize_native_observations([entry], arm, 2)
            )
        )

    def test_cell_selection_floors_and_hard_veto(self):
        entry = next(
            e for e in self.derive(self.plan("scan", ["work"])) if e["metric"] == "p99"
        )
        plan = self.plan("scan", ["work"])
        slot = lambda name, order: {
            "id": name,
            "order": order,
            "arm_descriptor": {"geometry": {"blocks": 1}},
        }
        plan["primary"] = [slot("p0", "fixed-first"), slot("p1", "candidate-first")]
        plan["reserve"] = [slot("r0", "candidate-first"), slot("r1", "fixed-first")]

        def arm(n=10000):
            return {
                "matched": True,
                "audit": {
                    "uncaptured_offers": 0,
                    "classes": {
                        "work": {
                            "score_tail_population": "offer_to_completion_ns",
                            "exact_timing": {"offer_to_completion_ns": {"n": n}},
                        }
                    },
                },
                "hard_failures": [],
            }

        def pair(name, order, status="observed", replaceable=False):
            return {
                "id": name,
                "order": order,
                "status": status,
                "replaceable": replaceable,
                "arms": {"fixed": arm(), "candidate": arm()},
            }

        replay = {
            "format": "paired-score-report-v1",
            "adapter": "native-blocks",
            "case": "case",
            "load": "nominal",
            "primary": [
                pair("p0", "fixed-first", "invalid", True),
                pair("p1", "candidate-first"),
            ],
            "reserve": [pair("r0", "candidate-first"), pair("r1", "fixed-first")],
            "selected": ["r1", "p1"],
        }

        def audit(value):
            with patch.object(registry, "derive", return_value=[entry]):
                return registry.audit_cell_populations(score, plan, value)

        result = audit(replay)
        self.assertEqual(result["selected"], ["r1", "p1"])
        self.assertTrue(result["population_complete"])
        self.assertEqual(result["status"], "inconclusive")
        bad = copy.deepcopy(replay)
        bad["reserve"][1]["arms"]["candidate"] = arm(9999)
        self.assertFalse(audit(bad)["population_complete"])
        bad["primary"][1]["arms"]["fixed"]["matched"] = False
        self.assertFalse(audit(bad)["population_complete"])
        bad["reserve"][0]["arms"]["fixed"]["hard_failures"] = ["hard veto"]
        self.assertEqual(audit(bad)["status"], "fail")
        bad["selected"] = ["r0", "p1"]
        with self.assertRaises(ValueError):
            audit(bad)


if __name__ == "__main__":
    unittest.main()
