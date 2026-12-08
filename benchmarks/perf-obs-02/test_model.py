import unittest

import model


def receipt(segments, elements, retries, cpu_per_completion, cohort):
    completions = 10
    return {
        "status": "ok",
        "useful_work_check": "PASS",
        "completed_operations": completions,
        "actual_segments": segments * completions,
        "elements": elements,
        "busy_retries": retries * completions,
        "queue_full_retries": 0,
        "process_cpu_ns": cpu_per_completion * completions,
        "cohort_id": cohort,
        "sample_id": f"{cohort}-{segments}-{elements}-{retries}",
        "analysis_stratum": {
            "arm": "ves-registered",
            "cache_protocol": "warm",
            "runtime_hooks_compiled": True,
            "binary_sha256": "synthetic-test-binary",
            "compiler_flags_sha256": "synthetic-test-flags",
            "cpu_mask": "0",
            "topology": "synthetic-test-topology",
            "governor": "synthetic-test-governor",
            "cgroup_limits": {"cpu.max": "max 100000"},
            "workload_seed": 1,
            "placement": "single-core-0",
        },
    }


class CostModelTest(unittest.TestCase):
    def test_recovers_coefficients_and_predicts_heldout_geometry(self):
        coefficients = (100.0, 5.0, 0.002, 10.0)
        geometries = [
            (1, 1000, 0),
            (2, 1000, 1),
            (3, 2000, 0),
            (4, 3000, 2),
            (5, 500, 3),
            (6, 2500, 1),
            (7, 4000, 4),
            (8, 1500, 0),
        ]

        def cpu(segment, elements, retries):
            a, b, c, d = coefficients
            return round(a + b * segment + c * elements + d * retries)

        training = [
            receipt(s, e, r, cpu(s, e, r), "exploratory") for s, e, r in geometries[:6]
        ]
        heldout = [
            receipt(s, e, r, cpu(s, e, r), "heldout") for s, e, r in geometries[6:]
        ]

        report = model.analyze_records(training, heldout)

        self.assertEqual(report["status"], "ok")
        fitted = report["model"]["coefficients"]
        for name, expected in zip(("A", "B", "C", "D"), coefficients):
            self.assertAlmostEqual(fitted[name], expected, places=7)
        self.assertEqual(report["model"]["heldout"]["rows"], 2)
        self.assertAlmostEqual(
            report["model"]["heldout"]["rmse_ns_per_completion"], 0.0
        )
        self.assertEqual(report["model"]["training"]["rows"], 6)

    def test_reports_collinear_geometry_without_coefficients(self):
        training = [
            receipt(segment, segment * 1000, 0, 100 + 7 * segment, "exploratory")
            for segment in (1, 2, 3, 4, 5, 6)
        ]
        heldout = [receipt(7, 7000, 0, 149, "heldout")]

        report = model.analyze_records(training, heldout)

        self.assertEqual(report["status"], "insufficient_identifiable_geometry")
        self.assertIsNone(report["model"]["coefficients"])
        self.assertGreater(
            report["model"]["collinearity"]["max_abs_correlation"], 0.999
        )

    def test_marks_failed_receipts_excluded_and_empty_data_not_run(self):
        failed = receipt(2, 1000, 0, 200, "exploratory")
        failed["status"] = "invalid"
        report = model.analyze_records([failed], [])

        self.assertEqual(report["status"], "not_run")
        self.assertEqual(
            report["exploratory"]["excluded"][0]["reason"], "status_not_ok"
        )
        self.assertIsNone(report["model"])

    def test_rejects_reused_cohort_and_mixed_strata(self):
        records = [
            receipt(s, e, r, 100 + 5 * s + 0.002 * e + 10 * r, "same")
            for s, e, r in (
                (1, 1000, 0),
                (2, 2000, 1),
                (3, 3000, 0),
                (4, 1500, 2),
                (5, 2500, 3),
                (6, 3500, 1),
            )
        ]
        reused = model.analyze_records(records, records)
        self.assertEqual(reused["status"], "unsupported_independence_or_stratum")
        self.assertIsNone(reused["model"])

        training = records[:5]
        heldout = [receipt(7, 4000, 2, 155, "fresh")]
        heldout[0]["analysis_stratum"]["arm"] = "ts-managed"
        mixed = model.analyze_records(training, heldout)
        self.assertEqual(mixed["status"], "unsupported_independence_or_stratum")
        self.assertIsNone(mixed["model"])

    def test_excludes_incomplete_or_wrong_typed_stratum(self):
        invalid = receipt(2, 2000, 1, 200, "exploratory")
        invalid["analysis_stratum"]["cgroup_limits"] = {}
        report = model.analyze_records([invalid], [])
        self.assertEqual(report["exploratory"]["accepted_receipts"], 0)
        self.assertEqual(
            report["exploratory"]["excluded"][0]["reason"],
            "analysis_stratum_incomplete",
        )


if __name__ == "__main__":
    unittest.main()
