import unittest

from reclaim_profiles import MIB, profile_targets, verdict


def phase(stage, *, combined="PASS", measured="PASS"):
    return {
        "stage": stage,
        "reclaim": {"status": "PASS"},
        "combined_pressure": {
            "status": combined,
            "high_events": int(combined == "PASS"),
            "stall_us": int(combined == "PASS"),
        },
        "fixture_pressure": {
            "status": measured,
            "high_events": int(measured == "PASS"),
            "stall_us": int(measured == "PASS"),
        },
    }


class ReclaimProfileTests(unittest.TestCase):
    def test_requires_pressure_during_fixture_not_only_during_stimulus(self):
        phases = [
            phase("baseline", combined="INVALID", measured="INVALID"),
            phase("step", measured="INVALID"),
        ]
        self.assertEqual(verdict(phases)["status"], "INVALID")
        phases[1] = phase("step")
        self.assertEqual(verdict(phases)["status"], "PASS")

    def test_pressure_removal_requires_inactive_window(self):
        phases = [
            phase("baseline", combined="INVALID", measured="INVALID"),
            phase("establish"),
            phase("remove"),
        ]
        self.assertEqual(
            verdict(phases)["reason"], "pressure-observed-in-inactive-stage"
        )
        phases[2] = phase("remove", combined="INVALID", measured="INVALID")
        self.assertEqual(verdict(phases)["status"], "PASS")

    def test_each_pressure_signal_invalidates_an_inactive_stage(self):
        for stage in ("baseline", "remove"):
            for counter in ("high_events", "stall_us"):
                row = phase(stage, combined="INVALID", measured="INVALID")
                row["combined_pressure"][counter] = 1
                self.assertEqual(
                    verdict([row])["reason"], "pressure-observed-in-inactive-stage"
                )

    def test_sequence_has_bounded_distinct_transitions(self):
        increasing = profile_targets("increasing", 16 * MIB)
        self.assertEqual([mib for _, mib in increasing], [5, 10, 15])
        stable = profile_targets("stable", 16 * MIB)
        self.assertEqual(stable[-1][1], stable[-2][1])
        self.assertEqual(profile_targets("removal", 16 * MIB)[-1][1], 0)
        with self.assertRaisesRegex(ValueError, "insufficient headroom"):
            profile_targets("sudden", 30 * MIB)
