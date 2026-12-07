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
        arms[arm] = {
            "matched": True,
            "observed_effective_work_sha256": digest,
            "started_monotonic_ns": begin,
            "finished_monotonic_ns": begin + 5,
        }
        observations[arm] = [
            {
                "host_id": "host",
                "boot_id": "boot",
                "process_id": f"{cell}-{arm}",
                "start_ns": begin,
                "end_ns": begin + 5,
            }
        ]
    return (
        (cell, "case", "load"),
        "slot",
        {
            "order": "fixed-first",
            "arm_descriptor": {"adapter": "native-blocks", "geometry": {"blocks": 1}},
            "arms": arms,
        },
        [block],
        observations,
    )


class MatrixIndependenceTests(unittest.TestCase):
    def setUp(self):
        self.first = attempt("scan", "a" * 64, 10)
        self.second = attempt("chase", "b" * 64, 30)

    def check(self):
        return scoring.check_matrix_independence(
            [self.first, self.second],
            [
                (self.first[0], self.first[1], "primary"),
                (self.second[0], self.second[1], "primary"),
            ],
            set(),
        )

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
        self.second[4]["fixed"][0]["process_id"] = self.first[4]["fixed"][0][
            "process_id"
        ]
        self.assertTrue(any("process reused" in x for x in self.check()))
        self.second = attempt("chase", "b" * 64, 12)
        self.assertTrue(any("overlaps" in x for x in self.check()))
        self.second[4]["fixed"][0]["boot_id"] = "other"
        self.assertTrue(any("host or boot" in x for x in self.check()))

    def test_null_arm_is_reported(self):
        self.first[2]["arms"]["fixed"] = None
        self.assertTrue(any("audit" in x for x in self.check()))

    def test_synthetic_and_lifetime_boundaries(self):
        self.first[2]["arm_descriptor"]["adapter"] = "synthetic-blocks"
        self.assertTrue(any("audit" in x for x in self.check()))
        self.first[2]["arm_descriptor"]["adapter"] = "native-blocks"
        self.first[4]["fixed"][0]["start_ns"] = 9
        self.first[4]["fixed"][0]["end_ns"] = 16
        self.assertEqual(self.check(), [])
        self.first[4]["fixed"][0]["start_ns"] = 11
        self.assertTrue(any("cover" in x for x in self.check()))
        self.first[4]["fixed"][0]["start_ns"] = 9
        self.first[4]["fixed"][0]["end_ns"] = 21
        self.assertTrue(any("overlaps" in x for x in self.check()))

    def test_multiblock_fresh_process_and_missing_observation(self):
        block = "c" * 64
        self.first[3].append(block)
        self.first[2]["arm_descriptor"]["geometry"]["blocks"] = 2
        effective = hashlib.sha256(
            b"".join(bytes.fromhex(x) for x in sorted(self.first[3]))
        ).hexdigest()
        for arm in ("fixed", "candidate"):
            self.first[2]["arms"][arm]["observed_effective_work_sha256"] = effective
        self.assertTrue(any("block observations" in x for x in self.check()))
        for arm in ("fixed", "candidate"):
            obs = copy.deepcopy(self.first[4][arm][0])
            obs["start_ns"] += 1
            self.first[4][arm].append(obs)
        self.assertTrue(any("process reused" in x for x in self.check()))

    def test_pair_envelopes_detect_interleaving(self):
        self.second = attempt("chase", "b" * 64, 20)
        self.first[2]["arms"]["candidate"]["started_monotonic_ns"] = 40
        self.first[2]["arms"]["candidate"]["finished_monotonic_ns"] = 45
        self.first[4]["candidate"][0]["start_ns"] = 40
        self.first[4]["candidate"][0]["end_ns"] = 45
        reasons = self.check()
        self.assertTrue(any("pair execution overlaps" in x for x in reasons))
        self.assertFalse(
            any(
                "execution overlaps" in x and "pair execution" not in x for x in reasons
            )
        )

    def test_frozen_arm_order(self):
        self.first[2]["order"] = "candidate-first"
        self.assertTrue(any("arm execution order" in x for x in self.check()))

    def test_descriptor_count_and_reversed_native_interval(self):
        self.first[2]["arm_descriptor"]["geometry"]["blocks"] = 2
        self.assertTrue(any("effective blocks" in x for x in self.check()))
        self.first[2]["arm_descriptor"]["geometry"]["blocks"] = 1
        self.first[2]["arms"]["fixed"]["started_monotonic_ns"] = 14
        self.first[2]["arms"]["fixed"]["finished_monotonic_ns"] = 11
        self.assertTrue(any("boundaries" in x for x in self.check()))

    def test_explicit_unused_reserve(self):
        expected = [
            (self.first[0], self.first[1], "primary"),
            (self.second[0], self.second[1], "reserve"),
        ]
        unused = {(self.second[0], self.second[1])}
        self.assertEqual(
            scoring.check_matrix_independence([self.first], expected, unused), []
        )
        self.assertTrue(
            scoring.check_matrix_independence([self.first], expected, set())
        )
        self.assertTrue(
            scoring.check_matrix_independence(
                [self.first, self.second], expected, unused
            )
        )
        self.assertTrue(
            scoring.check_matrix_independence(
                [self.first], expected, {(self.first[0], self.first[1])}
            )
        )

    def test_missing_attempts_and_duplicate(self):
        self.assertTrue(
            scoring.check_matrix_independence(
                [], [(self.first[0], self.first[1], "primary")], set()
            )
        )
        self.assertTrue(
            any(
                "duplicate" in x
                for x in scoring.check_matrix_independence(
                    [self.first, copy.deepcopy(self.first)],
                    [(self.first[0], self.first[1], "primary")],
                    set(),
                )
            )
        )


if __name__ == "__main__":
    unittest.main()
