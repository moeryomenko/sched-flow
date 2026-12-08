import unittest

from capacity_run import audit_budget_epochs


class CapacityEpochTest(unittest.TestCase):
    def test_budget_reduction_requires_sustained_debt_clearance(self):
        def epoch(round, target, committed):
            return {
                "round": round,
                "target_bytes": target,
                "committed_bytes": committed,
                "cached_or_reserved_bytes": 4,
                "debt_bytes": max(0, committed - target),
                "remote_pending_bytes": 0,
            }

        row = {
            "phase_transition": "budget-reduction",
            "transition_round": 3,
            "initial_budget_bytes": 64,
            "final_phase_budget_bytes": 16,
            "credit_epochs": [
                epoch(0, 64, 32),
                epoch(1, 64, 32),
                epoch(2, 64, 32),
                epoch(3, 16, 24),
                epoch(4, 16, 16),
                epoch(5, 16, 17),
            ],
        }
        report = audit_budget_epochs(row, "budget-reduction", "adaptive", 64, 6)
        self.assertIsNone(report["sampled_debt_free_suffix_rounds_to_target"])
        self.assertEqual(report["sampled_peak_debt_bytes"], 8)
        self.assertEqual(report["sampled_committed_direction_changes"], 1)
        row["credit_epochs"][-1] = epoch(5, 16, 16)
        report = audit_budget_epochs(row, "budget-reduction", "adaptive", 64, 6)
        self.assertEqual(report["sampled_debt_free_suffix_rounds_to_target"], 1)
        row["credit_epochs"][-1] = epoch(5, 16, 65)
        with self.assertRaisesRegex(ValueError, "hard ceiling"):
            audit_budget_epochs(row, "budget-reduction", "adaptive", 64, 6)

    def test_fixed_baseline_keeps_initial_budget(self):
        row = {
            "phase_transition": "budget-recovery",
            "transition_round": 5,
            "initial_budget_bytes": 16,
            "final_phase_budget_bytes": 16,
        }
        self.assertEqual(
            audit_budget_epochs(row, "budget-recovery", "fixed", 64, 10),
            {"status": "fixed-budget", "budget_bytes": 16},
        )
        with self.assertRaisesRegex(ValueError, "final_phase_budget"):
            audit_budget_epochs(
                row | {"final_phase_budget_bytes": 64},
                "budget-recovery",
                "fixed",
                64,
                10,
            )
