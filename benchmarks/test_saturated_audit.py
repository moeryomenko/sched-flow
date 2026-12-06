"""Small synthetic capture used only to test invariant re-derivation."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from saturated_audit import audit, replay_permits


def smoke():
    return [
        dict(type="trial", scope="development-only", release_score=None, mode="smoke",
             policy="fixed1", workload="scalar-integer", start_ns=20, end_ns=40,
             coordinator=1, coordinator_shared=False, coordinator_verified=True,
             steps=25, ves_percent=0, origin_ns=19, offered_per_core_per_second=0,
             background_mib_per_second=0, background_migrated=False, background_modeled_bytes=0),
        dict(type="core", primary=0, peer=8, auxiliary_cpu=9, accepted=1, completed=1, failed=0,
             rejected=0, trace_loss=0, occupancy_checks=2, occupancy_at_limit=1,
             occupancy_violations=0, overload=0, missed=0, permit_events=2),
        dict(type="task", core=0, generation=1, **{"class": "ts"}, submitted_ns=19, scheduled_ns=19, offer=1,
             accepted_ns=20, dispatched_ns=22, started_ns=23, ended_ns=33, retired_ns=37,
             grant_sequence=1, settlement_sequence=2, settled_ns=35,
             entry_cpu=8, exit_cpu=8, measured_units=25, valid=True, phase=0),
    ]


class SaturatedAuditTest(unittest.TestCase):
    def test_permit_replay_rejects_grants_during_reduction(self):
        events = [(1, 1, "grant", 1), (2, 1, "grant", 2),
                  (3, 2, "limit", 1), (4, 3, "settle", 1),
                  (5, 4, "settle", 2), (6, 5, "grant", 3),
                  (7, 6, "settle", 3)]
        self.assertEqual(replay_permits(events, 7, 2), 2)
        with self.assertRaisesRegex(ValueError, "illegal permit grant"):
            replay_permits(events[:4] + [(5, 4, "grant", 3)], 5, 2)
        with self.assertRaisesRegex(ValueError, "gap or duplicate"):
            replay_permits(events[:4] + events[5:], 6, 2)

    def test_derives_measured_results(self):
        report = audit(smoke())
        self.assertEqual(report["status"], "smoke")
        self.assertEqual(report["scope"], "development-only")
        self.assertIsNone(report["release_score"])
        self.assertFalse(report["queue_saturation_observed"])
        core = report["cores"][0]
        self.assertEqual(core["carry_in"], 1)
        self.assertEqual(core["classes"]["ts"]["completed_units_by_workload"], {"scalar-integer": 25})
        self.assertEqual(core["classes"]["ts"]["publication_to_retirement_ns"]["p99"], 18)

    def test_open_loop_accounts_for_every_offer(self):
        rows = smoke()
        rows[0].update(mode="open-loop", start_ns=1_000_000_019,
                       end_ns=3_000_000_019, offered_per_core_per_second=1,
                       offer_deadline_ns=10_000_000)
        rows[1].update(rejected=1, missed=1)
        rows[2]["measured_units"] = 0
        rows.extend([
            dict(type="offer_drop", core=0, offer=2, **{"class": "ts"},
                 scheduled_ns=1_000_000_019, decided_ns=1_000_000_020,
                 attempted_ns=1_000_000_019, disposition="publication_rejected"),
            dict(type="offer_drop", core=0, offer=3, **{"class": "ts"},
                 scheduled_ns=2_000_000_019, decided_ns=3_000_000_019,
                 disposition="cutoff"),
        ])
        result = audit(rows)["cores"][0]["classes"]["ts"]
        self.assertEqual(result["warmup_offers"], {"on_time": 1})
        self.assertEqual(result["measurement_offers"],
                         {"publication_rejected": 1, "cutoff": 1})
        self.assertIsNone(result["all_offer_p99_ns"])
        self.assertFalse(result["all_offer_p99_finite"])
        with self.assertRaisesRegex(ValueError, "offer"):
            audit(rows[:-1])
        with self.assertRaisesRegex(ValueError, "offer"):
            audit(rows + [rows[-1]])

    def test_open_loop_retirement_after_deadline_counts_as_timeout(self):
        rows = smoke()
        rows[0].update(mode="open-loop", start_ns=19, end_ns=1_000_000_019,
                       offered_per_core_per_second=1, offer_deadline_ns=10_000_000)
        rows[2]["retired_ns"] = 10_000_020
        result = audit(rows)["cores"][0]["classes"]["ts"]
        self.assertEqual(result["measurement_offers"], {"retirement_timeout": 1})
        self.assertIsNone(result["all_offer_p99_ns"])

    def test_all_offer_p99_includes_exact_deadline_and_failure_boundary(self):
        for failures in (1, 2):
            rows = smoke()[:2]
            rows[0].update(mode="open-loop", start_ns=19, end_ns=1_000_000_019,
                           offered_per_core_per_second=100, offer_deadline_ns=10_000_000)
            timely = 100 - failures
            rows[1].update(accepted=timely, completed=timely,
                           missed=failures, permit_events=2 * timely)
            for offer in range(1, 101):
                scheduled = 19 + (offer - 1) * 10_000_000
                if offer <= timely:
                    task = smoke()[2]
                    task.update(generation=offer, offer=offer, scheduled_ns=scheduled,
                                submitted_ns=scheduled, accepted_ns=scheduled,
                                dispatched_ns=scheduled + 1, started_ns=scheduled + 2,
                                ended_ns=scheduled + 9_999_998,
                                settled_ns=scheduled + 9_999_999,
                                retired_ns=scheduled + 10_000_000,
                                grant_sequence=2 * offer - 1, settlement_sequence=2 * offer)
                    rows.append(task)
                else:
                    rows.append(dict(type="offer_drop", core=0, offer=offer,
                                     **{"class": "ts"}, scheduled_ns=scheduled,
                                     decided_ns=1_000_000_019, disposition="cutoff"))
            result = audit(rows)["cores"][0]["classes"]["ts"]
            self.assertEqual(result["measurement_offers"], {"on_time": timely, "cutoff": failures})
            self.assertEqual(result["all_offer_p99_finite"], failures == 1)
            self.assertEqual(result["all_offer_p99_ns"], 10_000_000 if failures == 1 else None)

    def test_rejects_bad_lifecycle_and_placement(self):
        for row, key, value in (
            (1, "trace_loss", 1), (1, "completed", 2),
            (1, "accepted", 2), (1, "occupancy_violations", 1),
            (2, "exit_cpu", 0), (2, "measured_units", 24),
            (2, "retired_ns", 30), (2, "valid", False),
        ):
            with self.subTest(key=key):
                rows = smoke()
                rows[row][key] = value
                with self.assertRaises(ValueError):
                    audit(rows)
        rows = smoke()
        with self.assertRaisesRegex(ValueError, "duplicate generation"):
            audit([*rows, rows[-1]])


if __name__ == "__main__":
    unittest.main()
