from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from saturated_smt_matrix import POLICIES, WORKLOADS, placements, plan


def observation(value):
    return {"value": value, "status": "available"}


def cpu(number, package, core, siblings):
    return {
        "cpu": number,
        "package_id": observation(package),
        "core_id": observation(core),
        "siblings": observation(siblings),
    }


class SmtMatrixTest(unittest.TestCase):
    def setUp(self):
        self.hardware = {
            "cpu_scope": {"effective_cpus": observation([4, 9, 21, 31])},
            "topology": [
                cpu(4, 1, 0, [4, 21, 42]),
                cpu(9, 1, 0, [9]),
                cpu(21, 1, 0, [4, 21]),
                cpu(31, 2, 0, [31]),
                cpu(42, 1, 0, [4, 42]),
            ],
        }

    def test_requires_permitted_reciprocal_sibling_and_distinct_core(self):
        self.assertEqual(
            placements(self.hardware, 4),
            {"isolated": None, "sibling": 21, "separate-core": 31},
        )
        self.hardware["cpu_scope"]["effective_cpus"] = observation([4, 9])
        self.assertEqual(
            placements(self.hardware, 4),
            {"isolated": None, "sibling": None, "separate-core": None},
        )
        with self.assertRaises(ValueError):
            placements(self.hardware, 42)

    def test_matrix_declares_missing_placement_and_never_qualifies_execution(self):
        self.hardware["topology"][2]["siblings"] = observation([21])
        result = plan(self.hardware, 4, 37)
        self.assertEqual(result, plan(self.hardware, 4, 37))
        self.assertEqual(
            len(result["cases"]),
            (len(WORKLOADS) - 1) * len(WORKLOADS) * len(POLICIES) * 3,
        )
        for row in result["cases"]:
            if row["placement"] == "sibling":
                self.assertEqual(row["status"], "UNSUPPORTED")
                self.assertEqual(row["reason"], "verified-placement-unavailable")
            else:
                self.assertEqual(row["status"], "NOT_RUN")
