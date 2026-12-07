import copy
import unittest

from test_smt_block import fixture, replay
import smt_payload


class PayloadTest(unittest.TestCase):
    def test_recurrence_matches_direct_iteration(self):
        for value in (0, 1, (1 << 64) - 1, 123456789):
            for count in (0, 1, 2, 25, 100):
                result = value
                for _ in range(count):
                    result = smt_payload.step(result)
                self.assertEqual(smt_payload.expected(value, count), result)
        self.assertEqual(smt_payload.step(0), 1442695040888963407)

    def test_payload_and_contrast(self):
        _, controls = fixture()
        plan = smt_payload.project(controls)
        self.assertEqual(
            smt_payload.payload(controls, 0, 1)["input"], smt_payload.step(43)
        )
        changed = copy.deepcopy(controls)
        changed["policy"] = "fixed2"
        self.assertEqual(smt_payload.digest(controls), smt_payload.digest(changed))
        changed["seed"] += 1
        self.assertNotEqual(smt_payload.digest(controls), smt_payload.digest(changed))
        self.assertNotEqual(
            smt_payload.payload(controls, 0, 1), smt_payload.payload(changed, 0, 1)
        )
        self.assertEqual(plan["schedule"]["offers_per_core"], 1)

    def test_audited_payload_witness_and_tampering(self):
        rows, controls = fixture()
        rows[0]["scalar_payload_version"] = 1
        expected = smt_payload.payload(controls, 0, 1)
        rows[2].update(
            payload_input=expected["input"], payload_output=expected["output"]
        )
        block = replay(rows, controls)
        self.assertEqual(smt_payload.verify(block)["checked"], 1)
        for field in ("payload_input", "payload_output"):
            bad = copy.deepcopy(block)
            bad["offers"][0][field] ^= 1
            with self.assertRaises(ValueError):
                smt_payload.verify(bad)
        for version in (None, True, 2):
            bad = copy.deepcopy(block)
            bad["scalar_payload_version"] = version
            with self.assertRaises(ValueError):
                smt_payload.verify(bad)

    def test_rejects_invalid_and_unsupported(self):
        _, controls = fixture()
        for changes in (
            {"seed": -1},
            {"seed": True},
            {"steps": 0},
            {"steps": 1 << 32},
            {"workload": "mixed"},
            {"policy": "adaptive"},
        ):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                smt_payload.project(dict(controls, **changes))
        for core, offer in ((1, 1), (0, 0), (0, 2), (True, 1)):
            with self.assertRaises(ValueError):
                smt_payload.payload(controls, core, offer)


if __name__ == "__main__":
    unittest.main()
