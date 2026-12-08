"""Small synthetic capture used only to test invariant re-derivation."""

from collections import defaultdict
from copy import deepcopy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "cpu-workloads"))
from saturated_audit import (
    audit,
    audit_policy_observations,
    final_controller_decision,
    progress_gaps,
    replay_permits,
)


class ProgressTest(unittest.TestCase):
    def test_controller_convergence_requires_terminal_guard_or_valid_fallback(self):
        windows = [
            dict(start_ns=6, observed_ns=10, limit=2, usable=True, retained=True)
        ]
        explore = (1, 5, "limit", 2, "explore")
        self.assertEqual(
            final_controller_decision([explore], windows, 0, 20)["decision"],
            "retained-dual",
        )
        fallback = (2, 15, "limit", 1, "guard_failed")
        result = final_controller_decision([explore, fallback], windows, 0, 20)
        self.assertEqual(result["decision"], "fallback")
        self.assertEqual(result["time_from_final_phase_start_ns"], 15)
        self.assertEqual(result["observed_after_decision_ns"], 5)
        self.assertEqual(
            final_controller_decision([explore, fallback], windows, 16, 20)["status"],
            "unavailable",
        )

    def test_retirement_gap_clips_and_merges_confirmed_backlog(self):
        self.assertEqual(
            progress_gaps([(0, 7), (6, 12), (15, 20)], [5, 11, 16], 4, 18), 6
        )
        self.assertIsNone(progress_gaps([(0, 1)], [], 4, 18))
        self.assertEqual(progress_gaps([(2, 20)], [], 4, 18), 14)

    def test_progress_diagnostics_is_opt_in(self):
        reference = audit(smoke())
        detailed = audit(smoke(), progress_diagnostics=True)
        core = detailed["cores"][0]
        progress = core.pop("progress_diagnostics")
        self.assertIsNone(progress["jain_on_time_demand_satisfaction"])
        self.assertEqual(progress["permit_transitions_per_second"], 0)
        core["classes"]["ts"].pop("progress_diagnostics")
        self.assertEqual(reference, detailed)


def smoke():
    return [
        dict(
            type="trial",
            scope="development-only",
            release_score=None,
            mode="smoke",
            policy="fixed1",
            workload="scalar-integer",
            start_ns=20,
            end_ns=40,
            coordinator=1,
            coordinator_shared=False,
            coordinator_verified=True,
            steps=25,
            ves_percent=0,
            origin_ns=19,
            offered_per_core_per_second=0,
            background_mib_per_second=0,
            background_migrated=False,
            background_modeled_bytes=0,
        ),
        dict(
            type="core",
            primary=0,
            peer=8,
            auxiliary_cpu=9,
            accepted=1,
            completed=1,
            failed=0,
            rejected=0,
            trace_loss=0,
            occupancy_checks=2,
            occupancy_at_limit=1,
            occupancy_violations=0,
            overload=0,
            missed=0,
            permit_events=2,
        ),
        dict(
            type="task",
            core=0,
            generation=1,
            **{"class": "ts"},
            submitted_ns=19,
            scheduled_ns=19,
            offer=1,
            accepted_ns=20,
            dispatched_ns=22,
            started_ns=23,
            ended_ns=33,
            retired_ns=37,
            grant_sequence=1,
            settlement_sequence=2,
            settled_ns=35,
            entry_cpu=8,
            exit_cpu=8,
            measured_units=25,
            valid=True,
            phase=0,
        ),
    ]


class SaturatedAuditTest(unittest.TestCase):
    def test_matrix_core_class_mapping_rejects_relabelled_ves(self):
        trial = smoke()
        trial[0].update(
            workload="scalar-integer+avx2-fma",
            placement_mode="matrix-separate",
            ves_percent=50,
        )
        trial[1]["ves_percent"] = 0
        trial[2]["measured_units"] = 1
        vector_core = trial[1] | dict(primary=2, peer=10, ves_percent=100)
        vector_task = trial[2] | {
            "core": 2,
            "class": "ves",
            "entry_cpu": 10,
            "exit_cpu": 10,
        }
        trial.extend([vector_core, vector_task])
        report = audit(trial)
        self.assertEqual(list(report["cores"][0]["classes"]), ["ts"])
        self.assertEqual(list(report["cores"][1]["classes"]), ["ves"])
        vector_core["ves_percent"] = 50
        with self.assertRaisesRegex(ValueError, "wrong core class ratio"):
            audit(trial)

    def test_class_pair_counts_completions_instead_of_adding_kernel_units(self):
        trial = smoke()
        trial[0].update(workload="mixed+avx2-fma")
        trial[2]["measured_units"] = 1
        report = audit(trial)
        self.assertEqual(
            report["cores"][0]["classes"]["ts"]["completed_units_by_workload"],
            {"scalar-integer": 1},
        )
        trial[2]["measured_units"] = 25
        with self.assertRaisesRegex(ValueError, "useful units"):
            audit(trial)

    def test_permit_replay_rejects_grants_during_reduction(self):
        events = [
            (1, 1, "grant", 1),
            (2, 1, "grant", 2),
            (3, 2, "limit", 1),
            (4, 3, "settle", 1),
            (5, 4, "settle", 2),
            (6, 5, "grant", 3),
            (7, 6, "settle", 3),
        ]
        self.assertEqual(replay_permits(events, 7, 2), 2)
        with self.assertRaisesRegex(ValueError, "illegal permit grant"):
            replay_permits(events[:4] + [(5, 4, "grant", 3)], 5, 2)
        with self.assertRaisesRegex(ValueError, "gap or duplicate"):
            replay_permits(events[:4] + events[5:], 6, 2)

    def test_pooled_observation_replay(self):
        window_ns = 100_000_000
        windows = []
        samples = defaultdict(list)

        def add_window(index, limit, latency, units):
            start = index * window_ns
            for cls in ("ts", "ves"):
                samples[len(windows)].extend(
                    (cls, start, start + latency, units, 0, start) for _ in range(60)
                )
            window = dict(
                start_ns=start,
                observed_ns=start + window_ns,
                phase=0,
                limit=limit,
                units=120 * units,
                backlog=True,
                overflow=False,
                eligible=True,
                usable=False,
                retained=False,
                guard_cohort=None,
                ts_samples=60,
                ves_samples=60,
                ts_p99_ns=latency,
                ves_p99_ns=latency,
            )
            if index in (2, 3, 4, 8, 9, 10):
                window.update(
                    usable=True,
                    guard_cohort=dict(
                        start_ns=start - 2 * window_ns,
                        units=360 * units,
                        ts_samples=180,
                        ves_samples=180,
                        ts_p99_ns=latency,
                        ves_p99_ns=latency,
                    ),
                )
            windows.append(window)

        for index in range(5):
            add_window(index, 1, 100, 1)
        for index in range(6, 11):
            add_window(index, 2, 120, 2)
        changes = [
            (1, 5 * window_ns, "limit", 2, "explore"),
            (2, 11 * window_ns, "limit", 1, "guard_failed"),
        ]

        def replay(rows, transitions=changes, latencies=samples):
            audit_policy_observations(
                rows, transitions, latencies, {"ts", "ves"}, 0, []
            )

        replay(windows)
        for name, value in (
            ("start_ns", 3 * window_ns),
            ("units", 50),
            ("ts_samples", 181),
            ("ves_p99_ns", 100),
        ):
            with self.subTest(field=name), self.assertRaisesRegex(
                ValueError, "pooled guard"
            ):
                corrupt = deepcopy(windows)
                corrupt[7]["guard_cohort"][name] = value
                replay(corrupt)
        corrupt = deepcopy(windows)
        corrupt[5]["guard_cohort"] = windows[4]["guard_cohort"]
        with self.assertRaisesRegex(ValueError, "pooled guard crosses"):
            replay(corrupt)
        with self.assertRaisesRegex(ValueError, "missing pooled guard transition"):
            replay(windows, changes[:-1])
        corrupt_samples = deepcopy(samples)
        omitted = corrupt_samples[0][0]
        corrupt_samples[0][0] = (*omitted[:-1], None)
        with self.assertRaisesRegex(
            ValueError, "missing or unexpected policy sample marker"
        ):
            replay(windows, latencies=corrupt_samples)
        trailing = deepcopy(samples)
        trailing_ns = windows[-1]["observed_ns"] + window_ns
        trailing[len(windows)].append(
            ("ts", trailing_ns, trailing_ns + 15, 1, 0, trailing_ns)
        )
        replay(windows, latencies=trailing)
        trailing[len(windows)][0] = omitted
        with self.assertRaisesRegex(ValueError, "points to a completed window"):
            replay(windows, latencies=trailing)
        corrupt_samples[0].pop(0)
        with self.assertRaisesRegex(ValueError, "marked tasks"):
            replay(windows, latencies=corrupt_samples)

    def test_pooled_guard_normalizes_exposure_and_counts_interrupted_rebuilds(self):
        window_ns = 100_000_000
        for baseline_delay, probe_delay, probe_units, outcome in (
            (10_000_000, 0, 100, "guard_failed"),
            (0, 10_000_000, 105, None),
            (0, 0, 120, "insufficient"),
        ):
            with self.subTest(outcome=outcome):
                windows = []
                samples = {}
                live = []
                transitions = []
                start = 0
                for index in range(14 if outcome == "insufficient" else 10):
                    explore = index < 5
                    delay = baseline_delay if explore else probe_delay
                    units = 100 if explore else probe_units
                    backlog = not (outcome == "insufficient" and index in (7, 10, 13))
                    observed = start + window_ns + delay
                    samples[index] = [("ts", start, start + 10, units, 0, start)] * 60
                    live = (live + [start])[-3:] if backlog else []
                    usable = len(live) == 3
                    cohort = (
                        dict(
                            start_ns=live[0],
                            units=180 * units,
                            ts_samples=180,
                            ts_p99_ns=10,
                            ves_samples=0,
                            ves_p99_ns=0,
                        )
                        if usable
                        else None
                    )
                    windows.append(
                        dict(
                            start_ns=start,
                            observed_ns=observed,
                            phase=0,
                            limit=1 if explore else 2,
                            units=60 * units,
                            backlog=backlog,
                            overflow=False,
                            eligible=backlog,
                            usable=usable,
                            retained=outcome is None and index == 9,
                            guard_cohort=cohort,
                            ts_samples=60,
                            ves_samples=0,
                            ts_p99_ns=10,
                            ves_p99_ns=0,
                        )
                    )
                    start = observed
                    if index == 4:
                        transitions.append((1, observed, "limit", 2, "explore"))
                        start += window_ns
                        live.clear()
                if outcome:
                    transitions.append((2, start, "limit", 1, outcome))
                audit_policy_observations(windows, transitions, samples, {"ts"}, 0, [])

    def test_pooled_observation_discards_partial_phase_window(self):
        window = 100_000_000
        boundary = 150_000_000
        observations = [
            dict(
                start_ns=0,
                observed_ns=window,
                phase=0,
                limit=1,
                units=1,
                backlog=True,
                overflow=False,
                eligible=True,
                usable=False,
                retained=False,
                guard_cohort=None,
                ts_samples=1,
                ves_samples=0,
                ts_p99_ns=15,
                ves_p99_ns=0,
            ),
            dict(
                start_ns=boundary,
                observed_ns=boundary + window,
                phase=1,
                limit=1,
                units=1,
                backlog=True,
                overflow=False,
                eligible=True,
                usable=False,
                retained=False,
                guard_cohort=None,
                ts_samples=1,
                ves_samples=0,
                ts_p99_ns=15,
                ves_p99_ns=0,
            ),
        ]
        samples = {
            0: [("ts", 0, 15, 1, 0, 0)],
            1: [
                ("ts", window, window + 1, 1, 0, window),
                ("ts", boundary, boundary + 15, 1, 1, boundary),
            ],
        }
        audit_policy_observations(observations, [], samples, {"ts"}, 0, [0, boundary])
        samples[1][1] = ("ts", boundary, boundary + 15, 1, 1, None)
        with self.assertRaisesRegex(
            ValueError, "missing or unexpected policy sample marker"
        ):
            audit_policy_observations(
                observations, [], samples, {"ts"}, 0, [0, boundary]
            )
        with self.assertRaisesRegex(ValueError, "missing initial pooled"):
            audit_policy_observations(
                observations[1:], [], samples, {"ts"}, 0, [0, boundary]
            )

    def test_derives_measured_results(self):
        report = audit(smoke())
        self.assertEqual(report["status"], "smoke")
        self.assertEqual(report["scope"], "development-only")
        self.assertIsNone(report["release_score"])
        self.assertFalse(report["queue_saturation_observed"])
        core = report["cores"][0]
        self.assertEqual(core["carry_in"], 1)
        self.assertEqual(
            core["classes"]["ts"]["completed_units_by_workload"], {"scalar-integer": 25}
        )
        self.assertEqual(
            core["classes"]["ts"]["publication_to_retirement_ns"]["p99"], 18
        )

    def test_open_loop_accounts_for_every_offer(self):
        rows = smoke()
        rows[0].update(
            mode="open-loop",
            start_ns=1_000_000_019,
            end_ns=3_000_000_019,
            offered_per_core_per_second=1,
            offer_deadline_ns=10_000_000,
        )
        rows[1].update(rejected=1, missed=1)
        rows[2]["measured_units"] = 0
        rows.extend(
            [
                dict(
                    type="offer_drop",
                    core=0,
                    offer=2,
                    **{"class": "ts"},
                    scheduled_ns=1_000_000_019,
                    decided_ns=1_000_000_020,
                    attempted_ns=1_000_000_019,
                    disposition="publication_rejected",
                ),
                dict(
                    type="offer_drop",
                    core=0,
                    offer=3,
                    **{"class": "ts"},
                    scheduled_ns=2_000_000_019,
                    decided_ns=3_000_000_019,
                    disposition="cutoff",
                ),
            ]
        )
        result = audit(rows)["cores"][0]["classes"]["ts"]
        self.assertEqual(result["warmup_offers"], {"on_time": 1})
        self.assertEqual(
            result["measurement_offers"], {"publication_rejected": 1, "cutoff": 1}
        )
        self.assertIsNone(result["all_offer_p99_ns"])
        self.assertFalse(result["all_offer_p99_finite"])
        with self.assertRaisesRegex(ValueError, "offer"):
            audit(rows[:-1])
        with self.assertRaisesRegex(ValueError, "offer"):
            audit(rows + [rows[-1]])

    def test_successor_deadline_is_versioned_and_audited(self):
        rows = smoke()
        rows[0].update(
            mode="open-loop",
            start_ns=19,
            end_ns=1_000_000_019,
            offered_per_core_per_second=1,
            offer_deadline_ns=4_000_000,
            open_loop_version=1,
        )
        rows[2]["retired_ns"] = 4_000_019
        result = audit(rows)["cores"][0]["classes"]["ts"]
        self.assertEqual(result["measurement_offers"], {"on_time": 1})
        rows[2]["retired_ns"] += 1
        result = audit(rows)["cores"][0]["classes"]["ts"]
        self.assertEqual(result["measurement_offers"], {"retirement_timeout": 1})
        for version, deadline in (
            (None, 4_000_000),
            (1, 10_000_000),
            (2, 4_000_000),
            (True, 4_000_000),
        ):
            rows[0]["open_loop_version"] = version
            rows[0]["offer_deadline_ns"] = deadline
            with self.assertRaises(ValueError):
                audit(rows)

    def test_open_loop_retirement_after_deadline_counts_as_timeout(self):
        rows = smoke()
        rows[0].update(
            mode="open-loop",
            start_ns=19,
            end_ns=1_000_000_019,
            offered_per_core_per_second=1,
            offer_deadline_ns=10_000_000,
        )
        rows[2]["retired_ns"] = 10_000_020
        result = audit(rows)["cores"][0]["classes"]["ts"]
        self.assertEqual(result["measurement_offers"], {"retirement_timeout": 1})
        self.assertIsNone(result["all_offer_p99_ns"])

    def test_all_offer_p99_includes_exact_deadline_and_failure_boundary(self):
        for failures in (1, 2):
            rows = smoke()[:2]
            rows[0].update(
                mode="open-loop",
                start_ns=19,
                end_ns=1_000_000_019,
                offered_per_core_per_second=100,
                offer_deadline_ns=10_000_000,
            )
            timely = 100 - failures
            rows[1].update(
                accepted=timely,
                completed=timely,
                missed=failures,
                permit_events=2 * timely,
            )
            for offer in range(1, 101):
                scheduled = 19 + (offer - 1) * 10_000_000
                if offer <= timely:
                    task = smoke()[2]
                    task.update(
                        generation=offer,
                        offer=offer,
                        scheduled_ns=scheduled,
                        submitted_ns=scheduled,
                        accepted_ns=scheduled,
                        dispatched_ns=scheduled + 1,
                        started_ns=scheduled + 2,
                        ended_ns=scheduled + 9_999_998,
                        settled_ns=scheduled + 9_999_999,
                        retired_ns=scheduled + 10_000_000,
                        grant_sequence=2 * offer - 1,
                        settlement_sequence=2 * offer,
                    )
                    rows.append(task)
                else:
                    rows.append(
                        dict(
                            type="offer_drop",
                            core=0,
                            offer=offer,
                            **{"class": "ts"},
                            scheduled_ns=scheduled,
                            decided_ns=1_000_000_019,
                            disposition="cutoff",
                        )
                    )
            result = audit(rows)["cores"][0]["classes"]["ts"]
            self.assertEqual(
                result["measurement_offers"], {"on_time": timely, "cutoff": failures}
            )
            self.assertEqual(result["all_offer_p99_finite"], failures == 1)
            self.assertEqual(
                result["all_offer_p99_ns"], 10_000_000 if failures == 1 else None
            )

    def test_rejects_bad_lifecycle_and_placement(self):
        for row, key, value in (
            (1, "trace_loss", 1),
            (1, "completed", 2),
            (1, "accepted", 2),
            (1, "occupancy_violations", 1),
            (2, "exit_cpu", 0),
            (2, "measured_units", 24),
            (2, "retired_ns", 30),
            (2, "valid", False),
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
