import copy
import hashlib
import unittest

import scoring


def attempt(cell, block, start):
    digest = hashlib.sha256(bytes.fromhex(block)).hexdigest()
    arms = {}
    observations = {}
    for i, arm in enumerate(("fixed", "candidate")):
        begin = start + i * 10
        arms[arm] = {"matched": True, "observed_effective_work_sha256": digest,
                     "started_monotonic_ns": begin, "finished_monotonic_ns": begin + 5}
        observations[arm] = {"host_id": "host", "boot_id": "boot",
                             "process_id": f"{cell}-{arm}", "start_ns": begin, "end_ns": begin + 5}
    return ((cell, "case", "load"), "slot", {"arms": arms}, [block], observations)


class MatrixIndependenceTests(unittest.TestCase):
    def setUp(self):
        self.first = attempt("scan", "a" * 64, 10)
        self.second = attempt("chase", "b" * 64, 30)

    def check(self):
        return scoring.check_matrix_independence([self.first, self.second], [(self.first[0], self.first[1]), (self.second[0], self.second[1])])

    def test_independent_observations(self):
        self.assertEqual(self.check(), [])

    def test_cross_cell_reused_block(self):
        self.second = attempt("chase", "a" * 64, 30)
        self.assertTrue(any("reused" in x for x in self.check()))

    def test_missing_and_mismatched_audit(self):
        self.second[2]["arms"]["fixed"]["matched"] = False
        self.second[4]["candidate"] = None
        reasons = self.check()
        self.assertTrue(any("audit" in x for x in reasons))
        self.assertTrue(any("missing independent" in x for x in reasons))

    def test_process_overlap_and_boot(self):
        self.second[4]["fixed"]["process_id"] = self.first[4]["fixed"]["process_id"]
        self.assertTrue(any("process reused" in x for x in self.check()))
        self.second = attempt("chase", "b" * 64, 12)
        self.assertTrue(any("overlaps" in x for x in self.check()))
        self.second[4]["fixed"]["boot_id"] = "other"
        self.assertTrue(any("host or boot" in x for x in self.check()))

    def test_missing_attempts_and_duplicate(self):
        self.assertTrue(scoring.check_matrix_independence([], [(self.first[0], self.first[1])]))
        self.assertTrue(any("duplicate" in x for x in scoring.check_matrix_independence([self.first, copy.deepcopy(self.first)], [(self.first[0], self.first[1])])))


if __name__ == "__main__":
    unittest.main()
