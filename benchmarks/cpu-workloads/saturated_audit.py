#!/usr/bin/env python3
"""Audit the SMT runner's development JSONL event stream."""

import argparse
from collections import defaultdict, deque
import hashlib
import json
from pathlib import Path

from saturated_stats import read_rows

SCOPE = {"scope": "development-only", "release_score": None}


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def integer(record, key, minimum=0):
    value = record.get(key)
    require(type(value) is int and value >= minimum, f"invalid {key}")
    return value


POLICY_WINDOW_NS = 100_000_000
POLICY_DWELL_NS = 500_000_000
POLICY_CLASS_CAPACITY = 8192
POLICY_CLASS_MINIMUM = 100
POLICY_CLASSES = ("ts", "ves")


def policy_p99(samples):
    return sorted(samples)[(len(samples) * 99 + 99) // 100 - 1] if samples else 0


def audit_policy_observations(windows, changes, samples, active, start, boundaries):
    """Replay the versioned cohorts and guard streaks from marked task retirements."""
    require(
        windows and windows[0]["start_ns"] == start,
        "missing initial pooled policy observation",
    )
    history = deque(maxlen=3)
    decisions = []
    baseline = None
    blocked = retained = False
    good = bad = invalid = 0
    applied_at = start
    limit = 1
    phase = 0
    previous_end = None
    last_closed = start
    changes = deque(changes)
    for index, window in enumerate(windows):
        low, high = window["start_ns"], window["observed_ns"]
        while changes and changes[0][1] <= low:
            _, timestamp, _, limit, reason = changes.popleft()
            if reason == "phase_reset":
                require(
                    any(applied_at < boundary <= timestamp for boundary in boundaries),
                    "phase reset without a new workload phase",
                )
            else:
                require(
                    decisions and decisions.pop() == reason,
                    "transition does not match the pooled guard decision",
                )
            require(
                low >= timestamp + POLICY_WINDOW_NS,
                "observation during transition cooldown",
            )
            applied_at = timestamp
            blocked = reason in ("guard_failed", "insufficient")
            history.clear()
            previous_end = None
            good = bad = invalid = 0
            retained = False
        require(not decisions, "missing pooled guard transition")
        require(
            not changes or changes[0][1] >= high,
            "transition inside controller observation",
        )
        require(window["limit"] == limit, "observation limit differs from permit trace")
        require(low >= applied_at, "observation precedes its permit state")
        phase_changed = window["phase"] != phase
        if phase_changed:
            require(limit == 1, "new workload phase lacks one-permit reset")
            phase = window["phase"]
            require(low >= boundaries[phase], "observation crosses a workload phase")
            if applied_at < boundaries[phase]:
                blocked = False
            history.clear()
            previous_end = None
            good = bad = invalid = 0
            retained = False
        require(
            previous_end is None or low == previous_end,
            "noncontiguous controller observations",
        )
        previous_end = high

        data = {cls: [] for cls in POLICY_CLASSES}
        units = 0
        overflow = False
        for cls, submitted, retired, work, task_phase, marked in samples.get(index, ()):
            # A phase reset discards the in-progress window without emitting
            # an observation. Its retirements have the next observation index.
            if (
                phase_changed
                and marked is not None
                and last_closed <= marked < low
                and retired < low
                and task_phase < phase
            ):
                continue
            belongs = (
                submitted >= applied_at
                and low <= retired < low + POLICY_WINDOW_NS
                and (not boundaries or task_phase == phase)
            )
            full = len(data[cls]) == POLICY_CLASS_CAPACITY
            overflow |= belongs and full
            expected_marker = low if belongs and not full else None
            require(
                marked == expected_marker, "missing or unexpected policy sample marker"
            )
            if expected_marker is not None:
                data[cls].append(retired - submitted)
                units += work
        require(
            window["units"] == units,
            "policy observation units differ from marked tasks",
        )
        for cls, latencies in data.items():
            n = len(latencies)
            require(
                n == window[f"{cls}_samples"]
                and window[f"{cls}_p99_ns"] == policy_p99(latencies),
                "policy observation samples differ from marked tasks",
            )
        last_closed = high
        require(window["overflow"] is overflow, "policy sample overflow mismatch")
        eligible = (
            not window["overflow"]
            and window["backlog"]
            and units > 0
            and high - low <= POLICY_WINDOW_NS + POLICY_WINDOW_NS // 10
        )
        require(window["eligible"] is eligible, "incorrect policy window eligibility")
        if eligible:
            history.append((low, units, data))
        else:
            history.clear()

        cohort = window["guard_cohort"]
        usable = False
        if len(history) == history.maxlen:
            require(type(cohort) is dict, "missing pooled guard cohort")
            require(
                integer(cohort, "start_ns") == history[0][0]
                and integer(cohort, "units") == sum(row[1] for row in history),
                "pooled guard span or units do not match its windows",
            )
            usable = True
            for cls in POLICY_CLASSES:
                latencies = [value for row in history for value in row[2][cls]]
                require(
                    integer(cohort, f"{cls}_samples") == len(latencies)
                    and integer(cohort, f"{cls}_p99_ns") == policy_p99(latencies),
                    "pooled guard samples differ from its windows",
                )
                if cls in active:
                    usable &= len(latencies) >= POLICY_CLASS_MINIMUM
        else:
            require(
                cohort is None,
                "pooled guard crosses an ineligible window, phase or state",
            )
        require(window["usable"] is usable, "incorrect pooled guard eligibility")

        elapsed = high - applied_at
        if not usable:
            good = bad = 0
            if not eligible or cohort is not None:
                invalid += 1
            if limit == 2 and invalid >= 3 and elapsed >= POLICY_DWELL_NS:
                decisions.append("insufficient")
        else:
            invalid = 0
            if limit == 1:
                if not blocked and elapsed >= POLICY_DWELL_NS:
                    baseline = (
                        cohort["units"],
                        {cls: cohort[f"{cls}_p99_ns"] for cls in active},
                    )
                    decisions.append("explore")
            else:
                require(
                    baseline is not None, "pooled guard lacks a one-permit baseline"
                )
                # Each cohort samples exactly three nominal windows.
                improves = 20 * cohort["units"] >= 21 * baseline[0] and all(
                    cohort[f"{cls}_p99_ns"] <= baseline[1][cls] * 1.10 for cls in active
                )
                good, bad = (good + 1, 0) if improves else (0, bad + 1)
                retained |= good >= 3
                if elapsed >= POLICY_DWELL_NS and bad >= 3:
                    decisions.append("guard_failed")
        require(window["retained"] is retained, "pooled guard retention mismatch")

    while changes:
        _, timestamp, _, _, reason = changes.popleft()
        if reason == "phase_reset":
            require(
                any(applied_at < boundary <= timestamp for boundary in boundaries),
                "phase reset without a new workload phase",
            )
        else:
            require(
                decisions and decisions.pop() == reason,
                "transition does not match the pooled guard decision",
            )
        applied_at = timestamp
    require(not decisions, "missing pooled guard transition")
    for _, _, _, _, _, marked in samples.get(len(windows), ()):
        require(
            marked is None or marked >= last_closed,
            "trailing policy sample points to a completed window",
        )


def coverage(intervals, start, end):
    """Measure union time. Overlapping tasks cannot multiply queue time."""
    total = 0
    right = start
    for low, high in sorted(intervals):
        low, high = max(low, start, right), min(high, end)
        if low < high:
            total += high - low
            right = high
    return total / (end - start)


def overlap(intervals, start, end):
    points = []
    for low, high in intervals:
        low, high = max(low, start), min(high, end)
        if low < high:
            points.extend(((low, 1), (high, -1)))
    active = maximum = both = 0
    previous = start
    for time, delta in sorted(points):
        if active == 2:
            both += time - previous
        active += delta
        maximum = max(maximum, active)
        previous = time
    return maximum, both


def quantiles(samples):
    if not samples:
        return None
    samples = sorted(samples)
    return {
        label: samples[(len(samples) * fraction + 999) // 1000 - 1]
        for label, fraction in (
            ("p50", 500),
            ("p95", 950),
            ("p99", 990),
            ("p99.9", 999),
        )
    }


def replay_permits(events, count, initial_limit, reductions=None):
    active = set()
    limit = initial_limit
    peak = 0
    previous = 0
    pending = None
    require(len(events) == count, "permit event count mismatch")
    for expected, (sequence, timestamp, kind, value) in enumerate(sorted(events), 1):
        require(sequence == expected, "gap or duplicate in permit sequence")
        require(timestamp >= previous, "permit events moved backwards in time")
        previous = timestamp
        if kind == "limit":
            require(value in (1, 2) and value != limit, "invalid permit limit change")
            require(pending is None, "new limit change before permit convergence")
            if value < limit and reductions is not None:
                pending = {
                    "sequence": sequence,
                    "active_at_change": len(active),
                    "applied_ns": timestamp,
                    "converged_ns": timestamp,
                }
                reductions.append(pending)
                if len(active) <= value:
                    pending = None
            limit = value
        elif kind == "grant":
            require(value not in active and len(active) < limit, "illegal permit grant")
            active.add(value)
            peak = max(peak, len(active))
        else:
            require(value in active, "settlement without a live permit")
            active.remove(value)
            if pending is not None and len(active) <= limit:
                pending["converged_ns"] = timestamp
                pending = None
    require(not active, "live permits after drain")
    return peak


def state_residency(intervals, transitions, initial, start, end):
    points = [
        (max(low, start), 1, None)
        for low, high in intervals
        if low < end and high > start
    ]
    points.extend(
        (min(high, end), -1, None)
        for low, high in intervals
        if low < end and high > start
    )
    points.extend((timestamp, 0, target) for _, timestamp, _, target in transitions)
    points.append((end, 0, None))
    observed = {limit: {"residency_ns": 0, "body_overlap_ns": 0} for limit in (1, 2)}
    active = 0
    limit = initial
    previous = start
    for timestamp, delta, target in sorted(points, key=lambda point: point[:2]):
        observed[limit]["residency_ns"] += timestamp - previous
        if active == 2:
            observed[limit]["body_overlap_ns"] += timestamp - previous
        previous = timestamp
        active += delta
        if target is not None:
            limit = target
    return observed


def check_environment(trial, pairs, helper_cpus, environment):
    argv = environment.get("argv")
    placement = trial.get("placement_mode")
    require(
        type(argv) is list
        and (len(argv) == 13 if placement else len(argv) in (7, 10, 11, 12))
        and all(type(arg) is str for arg in argv),
        "invalid captured arguments",
    )
    start = trial["start_ns"]
    end = trial["end_ns"]
    origin = trial["origin_ns"]
    require(
        (start - origin) % 1_000_000_000 == 0 and (end - start) % 1_000_000_000 == 0,
        "capture duration differs from CLI precision",
    )
    expected = [
        len(pairs),
        trial["policy"],
        trial["ves_percent"],
        (start - origin) // 1_000_000_000,
        (end - start) // 1_000_000_000,
        trial["steps"],
        trial["workload"],
        trial["footprint_kib"],
        trial["seed"],
        trial["offered_per_core_per_second"],
        trial["background_mib_per_second"],
    ]
    defaults = ["scalar-integer", "0", "42", "0", "0"]
    if placement:
        require(
            argv[-1] == placement, "runtime placement differs from captured arguments"
        )
    actual = argv[1:-1] if placement else argv[1:]
    actual += defaults[len(actual) - 6 :]
    for index in (0, 2, 3, 4, 5, 7, 8, 9, 10):
        require(
            actual[index].isascii() and actual[index].isdigit(),
            "invalid recorded numeric argument",
        )
        actual[index] = int(actual[index])
    require(actual == expected, "runtime header differs from the captured arguments")
    cpus = environment.get("effective_affinity")
    siblings = environment.get("siblings")
    require(
        type(cpus) is list
        and all(type(cpu) is int and cpu >= 0 for cpu in cpus)
        and type(siblings) is dict,
        "invalid captured topology",
    )
    allocated = (
        {cpu for pair in pairs for cpu in pair} | {trial["coordinator"]} | helper_cpus
    )
    if trial["background_mib_per_second"]:
        allocated.add(trial["background_cpu"])
    require(allocated <= set(cpus), "CPU outside captured effective affinity")
    checks = list(pairs)
    checks.extend(
        (trial["coordinator"], cpu)
        for cpu in helper_cpus
        if cpu != trial["coordinator"]
    )
    if trial["background_mib_per_second"]:
        checks.append((trial["coordinator"], trial["background_cpu"]))
    for first, second in checks:
        pair = tuple(sorted((first, second)))
        valid = {f"{pair[0]},{pair[1]}"}
        if pair[1] == pair[0] + 1:
            valid.add(f"{pair[0]}-{pair[1]}")
        require(
            all(siblings.get(str(cpu)) in valid for cpu in pair),
            "capture did not certify the sibling pair",
        )
    if placement:
        allowed_pairs = []
        for first in sorted(set(cpus)):
            siblings_text = siblings.get(str(first), "")
            separator = "," if "," in siblings_text else "-"
            fields = siblings_text.split(separator)
            if len(fields) != 2 or not all(field.isdecimal() for field in fields):
                continue
            left, right = map(int, fields)
            if (
                left == first < right
                and right in cpus
                and (separator == "," or right == first + 1)
            ):
                if siblings.get(str(right)) == siblings_text:
                    allowed_pairs.append((left, right))
        require(len(allowed_pairs) >= 3, "missing matrix topology")
        selected = (
            allowed_pairs[:2]
            if placement == "matrix-separate"
            else [allowed_pairs[placement == "matrix-isolated-ves-peer"]]
        )
        require(pairs == selected, "incorrect matrix worker placement")
        coordinator, helper = allowed_pairs[2]
        require(
            trial["coordinator"] == coordinator and helper_cpus == {helper},
            "incorrect matrix coordinator placement",
        )


def final_controller_decision(changes, windows, phase_start, end):
    """Describe the final phase's last decision backed by a controller guard."""
    phase_changes = [
        (stamp, reason) for _, stamp, _, _, reason in changes if stamp >= phase_start
    ]
    stamp, reason = phase_changes[-1] if phase_changes else (phase_start, None)
    if reason in ("guard_failed", "insufficient"):
        outcome = "fallback"
    else:
        retained = next(
            (
                window["observed_ns"]
                for window in windows
                if window["start_ns"] >= stamp
                and window["limit"] == 2
                and window["usable"]
                and window["retained"]
            ),
            None,
        )
        if retained is None:
            return {"status": "unavailable", "reason": "no-observed-final-decision"}
        stamp, outcome = retained, "retained-dual"
    return {
        "status": "available",
        "decision": outcome,
        "time_from_final_phase_start_ns": stamp - phase_start,
        "observed_after_decision_ns": end - stamp,
    }


def progress_gaps(queued, completions, start, end):
    """Measure gaps in retirement while continuously confirmed backlog exists."""
    backlog = []
    for left, right in sorted((max(a, start), min(b, end)) for a, b in queued):
        if left >= right:
            continue
        if backlog and left <= backlog[-1][1]:
            backlog[-1][1] = max(backlog[-1][1], right)
        else:
            backlog.append([left, right])
    index = longest = 0
    for left, right in backlog:
        while index < len(completions) and completions[index] <= left:
            index += 1
        previous = left
        while index < len(completions) and completions[index] < right:
            longest = max(longest, completions[index] - previous)
            previous = completions[index]
            index += 1
        longest = max(longest, right - previous)
    return longest if backlog else None


def audit(rows, environment=None, *, progress_diagnostics=False):
    records = iter(rows)
    trial = next(records, None)
    require(
        type(trial) is dict and trial.get("type") == "trial", "missing trial header"
    )
    require(
        trial.get("scope") == SCOPE["scope"]
        and "release_score" in trial
        and trial["release_score"] is None,
        "invalid trial scope",
    )
    policy = trial.get("policy")
    require(policy in ("fixed1", "fixed2", "adaptive"), "unsupported policy")
    workload = trial.get("workload")
    pair_workloads = workload.split("+") if isinstance(workload, str) else []
    class_pair = len(pair_workloads) == 2 and all(
        kind
        in (
            "scalar-integer",
            "avx2-fma",
            "avx512-fma",
            "pointer-chase",
            "vector-stream",
            "mixed",
        )
        for kind in pair_workloads
    )
    require(
        class_pair
        or workload
        in (
            "scalar-integer",
            "branch",
            "avx2-fma",
            "avx512-fma",
            "pointer-chase",
            "vector-stream",
            "mixed",
            "phase-switch",
        ),
        "unsupported workload",
    )
    permits = 2 if policy == "fixed2" else 1
    pooled = "controller_observation_version" in trial
    require(
        not pooled
        or (
            policy == "adaptive"
            and integer(trial, "controller_observation_version") == 2
        ),
        "unsupported policy observation version",
    )
    start = integer(trial, "start_ns")
    end = integer(trial, "end_ns", start + 1)
    duration = end - start
    require(0 < duration <= 120_000_000_000, "measurement duration exceeds bounds")
    elapsed = duration / 1e9
    boundaries = (
        list(range(start, end, 5_000_000_000)) if workload == "phase-switch" else []
    )
    mode = trial.get("mode")
    require(mode in ("smoke", "saturation", "open-loop"), "unknown trial mode")
    require(mode != "saturation" or 30 <= elapsed <= 120, "invalid measurement length")
    origin = integer(trial, "origin_ns")
    require(0 <= start - origin <= 10_000_000_000, "invalid warmup window")
    require(
        mode != "saturation" or start - origin == 10_000_000_000,
        "saturation warmup must be ten seconds",
    )
    rate = integer(trial, "offered_per_core_per_second")
    require(
        rate <= 100_000 and bool(rate) == (mode == "open-loop"), "wrong offered rate"
    )
    offers, remainder = divmod((end - origin) * rate, 1_000_000_000)
    require(remainder == 0, "arrival window contains partial offer")
    require(offers <= 1_000_000, "open-loop schedule exceeds trace capacity")
    background_rate = integer(trial, "background_mib_per_second")
    require(
        trial.get("background_migrated") is False, "background CPU placement unverified"
    )
    background_bytes = integer(trial, "background_modeled_bytes")
    require(
        (background_rate > 0) == (background_bytes > 0), "invalid background traffic"
    )
    require(
        trial.get("coordinator_verified") is True, "coordinator placement unverified"
    )
    steps = integer(trial, "steps", 1)
    trial_percent = integer(trial, "ves_percent")
    require(trial_percent in (0, 25, 50, 75, 100), "unsupported class ratio")
    placement = trial.get("placement_mode")
    matrix_percentages = {
        "matrix-siblings": (50,),
        "matrix-separate": (0, 100),
        "matrix-isolated-ts": (0,),
        "matrix-isolated-ves": (100,),
        "matrix-isolated-ves-peer": (100,),
    }
    require(
        placement is None
        or (
            class_pair
            and isinstance(placement, str)
            and placement in matrix_percentages
            and trial_percent == 50
            and background_rate == 0
        ),
        "invalid matrix placement",
    )
    active = {"ts", "ves"}
    if trial_percent == 0:
        active.remove("ves")
    if trial_percent == 100:
        active.remove("ts")

    deadline_budget = integer(trial, "offer_deadline_ns", 1) if rate else 0
    version = trial.get("open_loop_version")
    require(
        version is None or (type(version) is int and version == 1 and rate),
        "unsupported open-loop version",
    )
    expected_deadline = 4_000_000 if version == 1 else 10_000_000
    require(
        not rate or deadline_budget == expected_deadline,
        "unsupported open-loop deadline",
    )
    cores = {}
    drops = defaultdict(list)
    tasks = defaultdict(dict)
    limits = defaultdict(list)
    windows = defaultdict(list)
    for record in records:
        require(type(record) is dict, "malformed trace record")
        kind = record.get("type")
        if kind == "core":
            primary = integer(record, "primary")
            require(primary not in cores, "duplicate core")
            cores[primary] = record
        elif kind == "limit":
            primary = integer(record, "core")
            require(
                policy == "adaptive" and primary in cores, "unexpected limit transition"
            )
            timestamp = integer(record, "timestamp_ns", start)
            require(timestamp < end, "limit transition outside measurement")
            target = integer(record, "limit")
            reason = record.get("reason")
            require(
                (target == 2 and reason == "explore")
                or (
                    target == 1
                    and reason in ("phase_reset", "guard_failed", "insufficient")
                ),
                "invalid transition reason",
            )
            limits[primary].append(
                (integer(record, "sequence", 1), timestamp, "limit", target, reason)
            )
        elif kind == "control_window":
            primary = integer(record, "core")
            require(
                policy == "adaptive" and primary in cores,
                "unexpected policy observation",
            )
            low = integer(record, "start_ns", start)
            high = integer(record, "observed_ns", low + 100_000_000)
            require(
                high < end
                and (
                    not windows[primary] or low >= windows[primary][-1]["observed_ns"]
                ),
                "overlapping or out-of-range policy observations",
            )
            phase = integer(record, "phase")
            require(
                phase
                == (
                    (high - start) // 5_000_000_000 if workload == "phase-switch" else 0
                ),
                "policy observation phase mismatch",
            )
            require(integer(record, "limit") in (1, 2), "invalid observation limit")
            units = integer(record, "units")
            for key in ("usable", "backlog", "retained"):
                require(type(record.get(key)) is bool, "invalid observation flag")
            pooled_fields = {"eligible", "overflow", "guard_cohort"}
            require(
                (
                    pooled_fields <= record.keys()
                    if pooled
                    else not pooled_fields & record.keys()
                ),
                "policy observation version does not match its fields",
            )
            if pooled:
                for key in ("eligible", "overflow"):
                    require(
                        type(record.get(key)) is bool, "invalid pooled observation flag"
                    )
            if not pooled and record["usable"]:
                require(
                    record["backlog"] and units and high - low <= 110_000_000,
                    "unqualified usable policy observation",
                )
            for cls in ("ts", "ves"):
                n = integer(record, f"{cls}_samples")
                p99 = integer(record, f"{cls}_p99_ns")
                if not pooled and record["usable"] and cls in active:
                    require(n >= 100 and p99 > 0, "missing class policy observations")
            windows[primary].append(record)
        elif kind == "offer_drop":
            primary = integer(record, "core")
            require(rate and primary in cores, "unexpected offer drop")
            drops[primary].append(record)
        elif kind == "task":
            primary = integer(record, "core")
            identifier = integer(record, "generation", 1)
            require(primary in cores, "task has no preceding core record")
            require(identifier not in tasks[primary], "duplicate generation")
            tasks[primary][identifier] = record
        else:
            raise ValueError("unexpected record type")

    require(len(cores) in (1, 2, 4, 7, 8), "invalid core count")
    pairs = [(primary, integer(core, "peer")) for primary, core in cores.items()]
    percentages = (
        matrix_percentages[placement] if placement else (trial_percent,) * len(cores)
    )
    require(len(percentages) == len(cores), "wrong matrix core count")
    for (primary, _), percent in zip(pairs, percentages):
        if placement or "ves_percent" in cores[primary]:
            require(
                integer(cores[primary], "ves_percent") == percent,
                "wrong core class ratio",
            )
    cpus = {cpu for pair in pairs for cpu in pair}
    require(len(cpus) == len(pairs) * 2, "overlapping sibling pairs")
    coordinator = integer(trial, "coordinator")
    require(
        trial.get("coordinator_shared") is (len(cores) == 8), "wrong coordinator mode"
    )
    require(
        (coordinator in cpus) == trial["coordinator_shared"],
        "unexpected coordinator placement",
    )
    if background_rate:
        background_cpu = integer(trial, "background_cpu")
        require(
            background_cpu != coordinator and background_cpu not in cpus,
            "unexpected background CPU allocation",
        )
    helper_cpus = {integer(core, "auxiliary_cpu") for core in cores.values()}
    require(len(helper_cpus) == 1, "inconsistent runtime helper placement")
    require(
        trial["coordinator_shared"] or not (cpus & helper_cpus),
        "runtime helper allocated to a measured worker",
    )
    if environment is not None:
        integer(trial, "seed")
        requested = integer(trial, "footprint_kib")
        footprint = sum(integer(core, "footprint_bytes") for core in cores.values())
        expected_bytes = (
            requested * 1024 * (len(cores) if requested in (16, 512) else 1)
        )
        if placement:
            for (primary, _), percent in zip(pairs, percentages):
                allocation_count = sum(
                    kind in ("pointer-chase", "vector-stream", "mixed")
                    for kind, enabled in zip(
                        pair_workloads, (percent < 100, percent > 0)
                    )
                    if enabled
                )
                require(
                    integer(cores[primary], "footprint_bytes")
                    == requested * 1024 * allocation_count,
                    "wrong matrix working set",
                )
            expected_bytes = footprint
        elif class_pair:
            expected_bytes *= sum(
                enabled and kind in ("pointer-chase", "vector-stream", "mixed")
                for kind, enabled in zip(
                    pair_workloads, (trial_percent < 100, trial_percent > 0)
                )
            )
        require(
            footprint == expected_bytes,
            "per-core footprints do not match configuration",
        )
        check_environment(trial, pairs, helper_cpus, environment)
    report = []
    for (primary, peer), percent in zip(pairs, percentages):
        active = {
            cls
            for cls, enabled in (("ts", percent < 100), ("ves", percent > 0))
            if enabled
        }
        core = cores[primary]
        accepted = integer(core, "accepted", 0 if rate else 1)
        require(
            integer(core, "completed") == accepted == len(tasks[primary]),
            "missing accepted or retired generation",
        )
        require(
            all(
                integer(core, key) == 0
                for key in ("failed", "trace_loss", "occupancy_violations")
            ),
            "failed task, trace loss, or permit violation",
        )
        rejected = integer(core, "rejected")
        overload = integer(core, "overload")
        missed = integer(core, "missed")
        if rate:
            require(
                accepted + rejected + overload + missed == offers,
                "open-loop offer dispositions do not conserve arrivals",
            )
        else:
            require(rejected + overload + missed == 0, "rejected saturation offer")
        checks = integer(core, "occupancy_checks", 1)
        require(
            integer(core, "occupancy_at_limit", 0 if rate else 1) <= checks,
            "invalid occupancy snapshots",
        )
        queue = defaultdict(list)
        intervals = []
        changes = sorted(limits[primary])
        transitions = [change[:4] for change in changes]
        previous_transition = start
        for _, timestamp, _, _, _ in changes:
            require(
                timestamp - previous_transition >= 500_000_000,
                "permit transition violated minimum dwell",
            )
            previous_transition = timestamp
        permit_events = list(transitions)
        residency = defaultdict(list)
        latencies = defaultdict(list)
        scheduled_latencies = defaultdict(list)
        offer_ids = set()
        dispositions = {
            name: defaultdict(lambda: defaultdict(int))
            for name in ("warmup", "measurement")
        }
        on_time = defaultdict(list)
        if progress_diagnostics:
            retirements = defaultdict(list)
            timely_work = defaultdict(lambda: defaultdict(int))
            timely_retirements = defaultdict(int)

        def register_offer(record):
            offer_id = integer(record, "offer", 1)
            require(offer_id not in offer_ids, "duplicate offer identifier")
            require(offer_id <= offers, "invalid offer identifier")
            offer_ids.add(offer_id)
            stamp = integer(record, "scheduled_ns", origin)
            require(
                stamp == origin + (offer_id - 1) * 1_000_000_000 // rate,
                "offer does not match open-loop schedule",
            )
            expected_vector = (((offer_id - 1) % 100) * percent) % 100 + percent >= 100
            cls = record.get("class")
            require(cls == ("ves" if expected_vector else "ts"), "offer class mismatch")
            return stamp, cls, "warmup" if stamp < start else "measurement"

        raw_drops = defaultdict(int)
        for record in drops[primary]:
            stamp, cls, window = register_offer(record)
            decided = integer(record, "decided_ns", stamp)
            reason = record.get("disposition")
            if reason == "cutoff":
                require(decided == end, "invalid offer cutoff")
            elif reason == "admission_timeout":
                require(
                    stamp + deadline_budget <= decided < end, "invalid offer expiration"
                )
            elif reason == "backlog_rejected":
                require(
                    decided < min(end, stamp + deadline_budget),
                    "invalid backlog rejection",
                )
            elif reason == "publication_rejected":
                attempted = integer(record, "attempted_ns", stamp)
                require(
                    attempted <= decided
                    and attempted < min(end, stamp + deadline_budget),
                    "invalid publication attempt",
                )
            else:
                raise ValueError("invalid offer disposition")
            raw_drops[reason] += 1
            dispositions[window][cls][reason] += 1
        if rate:
            require(
                (
                    raw_drops["publication_rejected"],
                    raw_drops["backlog_rejected"],
                    raw_drops["admission_timeout"] + raw_drops["cutoff"],
                )
                == (rejected, overload, missed),
                "offer drops do not match counters",
            )
        per_workload = defaultdict(lambda: defaultdict(int))
        policy_samples = defaultdict(list)
        last_policy_index = 0
        carry_in = carry_out = permit_carry_in = permit_carry_out = 0
        for identifier, task in tasks[primary].items():
            require(identifier <= accepted, "generation outside accepted range")
            cls = task.get("class")
            offer_id = integer(task, "offer", 1)
            if rate:
                _, _, window = register_offer(task)
            else:
                require(offer_id == identifier, "invalid offer identifier")
            expected_vector = (((offer_id - 1) % 100) * percent) % 100 + percent >= 100
            require(
                cls == ("ves" if expected_vector else "ts"),
                "class mix differs from configuration",
            )
            entry, exit_cpu = (integer(task, key) for key in ("entry_cpu", "exit_cpu"))
            require(
                entry in (primary, peer) and entry == exit_cpu,
                "unexpected worker placement",
            )
            scheduled = integer(task, "scheduled_ns", origin)
            submitted = integer(task, "submitted_ns", scheduled)
            require(
                scheduled
                == (
                    origin + (offer_id - 1) * 1_000_000_000 // rate
                    if rate
                    else submitted
                ),
                "arrival does not match open-loop schedule",
            )
            confirmed = integer(task, "accepted_ns", submitted)
            dispatched = integer(task, "dispatched_ns", submitted)
            entered = integer(task, "started_ns", dispatched)
            ended = integer(task, "ended_ns", entered)
            settled = integer(task, "settled_ns", ended)
            retired = integer(task, "retired_ns", settled)
            grant_sequence = integer(task, "grant_sequence", 1)
            settle_sequence = integer(task, "settlement_sequence", grant_sequence + 1)
            permit_events.extend(
                (
                    (grant_sequence, dispatched, "grant", identifier),
                    (settle_sequence, settled, "settle", identifier),
                )
            )
            require(task.get("valid") is True, "incorrect or failed task")
            require(submitted < end, "admitted after measurement cutoff")
            phase = integer(task, "phase")
            phase_stamp = scheduled if rate else submitted
            require(
                phase == max(0, (phase_stamp - start) // 5_000_000_000),
                "task does not match the scheduled phase",
            )
            task_workload = workload
            if class_pair:
                task_workload = pair_workloads[cls == "ves"]
                if task_workload == "mixed":
                    vector_offers = offer_id * percent // 100
                    class_offer = (
                        vector_offers if cls == "ves" else offer_id - vector_offers
                    )
                    task_workload = (
                        "pointer-chase"
                        if ((class_offer - 1) // 4) % 2
                        else "scalar-integer"
                    )
            elif workload == "mixed":
                task_workload = "pointer-chase" if cls == "ves" else "scalar-integer"
            if workload == "phase-switch":
                task_workload = "pointer-chase" if phase % 2 else "scalar-integer"
            units = (
                1
                if class_pair
                else steps * (64 if task_workload in ("avx2-fma", "avx512-fma") else 1)
            )
            if pooled:
                index = integer(task, "policy_observation_index", last_policy_index)
                require(
                    index <= len(windows[primary]), "invalid policy observation index"
                )
                last_policy_index = index
                marked = None
                if "policy_sample_ns" in task:
                    marked = integer(task, "policy_sample_ns", start)
                    require(
                        marked <= retired < marked + POLICY_WINDOW_NS,
                        "marked policy sample outside its window",
                    )
                policy_samples[index].append(
                    (cls, submitted, retired, units, phase, marked)
                )
            else:
                require(
                    not {"policy_sample_ns", "policy_observation_index"} & task.keys(),
                    "policy sample fields without a pooled controller version",
                )
            measured = start <= retired < end
            require(
                integer(task, "measured_units") == (units if measured else 0),
                "useful units do not match completion time",
            )
            intervals.append((entered, ended))
            residency[entry].append((entered, ended))
            # Publication may complete after a worker starts. Count only the
            # conservative interval confirmed by the coordinator.
            if confirmed < dispatched:
                queue[cls].append((confirmed, dispatched))
            if measured:
                carry_in += submitted < start
                latencies[cls].append(retired - submitted)
                per_workload[cls][task_workload] += units
                if progress_diagnostics:
                    retirements[cls].append(retired)
            if rate:
                require(
                    submitted < scheduled + deadline_budget,
                    "accepted offer submitted after deadline",
                )
                latency = retired - scheduled
                timely = latency <= deadline_budget
                dispositions[window][cls][
                    "on_time" if timely else "retirement_timeout"
                ] += 1
                if window == "measurement":
                    scheduled_latencies[cls].append(latency)
                    if timely:
                        on_time[cls].append(latency)
                        if progress_diagnostics and measured:
                            timely_work[cls][task_workload] += units
                            timely_retirements[cls] += 1
            carry_out += retired >= end
            permit_carry_in += dispatched < start <= settled
            permit_carry_out += dispatched < end <= settled
        if pooled:
            audit_policy_observations(
                windows[primary], changes, policy_samples, active, start, boundaries
            )
        reductions = []
        if rate:
            require(
                len(offer_ids) == offers, "offer ledger does not cover the schedule"
            )
        peak_permits = replay_permits(
            permit_events, integer(core, "permit_events"), permits, reductions
        )
        ready_intervals = [span for cls in active for span in queue[cls]]
        backlog_peak, _ = overlap(ready_intervals, start, end)
        maximum, overlap_ns = overlap(intervals, start, end)
        require(
            maximum <= (2 if policy == "adaptive" else permits),
            "running tasks exceeded the physical permit cap",
        )
        states = state_residency(intervals, transitions, permits, start, end)
        require(
            all(overlap(spans, start, end)[0] <= 1 for spans in residency.values()),
            "overlap on the same logical CPU",
        )
        classes = {
            cls: {
                "queue_nonempty_fraction": coverage(queue[cls], start, end),
                "samples": len(latencies[cls]),
                "completed_units_by_workload": dict(per_workload[cls]),
                "units_per_second_by_workload": {
                    kind: units / elapsed for kind, units in per_workload[cls].items()
                },
                "publication_to_retirement_ns": quantiles(latencies[cls]),
                "scheduled_latency_samples": len(scheduled_latencies[cls]),
                "scheduled_to_retirement_ns": quantiles(scheduled_latencies[cls]),
            }
            for cls in sorted(active)
        }
        if rate:
            for cls, result in classes.items():
                measured = dispositions["measurement"][cls]
                count = sum(measured.values())
                rank = (count * 99 + 99) // 100
                finite = 0 < rank <= len(on_time[cls])
                result.update(
                    warmup_offers=dict(dispositions["warmup"][cls]),
                    measurement_offers=dict(measured),
                    all_offer_p99_finite=finite,
                    all_offer_p99_ns=sorted(on_time[cls])[rank - 1] if finite else None,
                )
        if progress_diagnostics:
            satisfaction = []
            for cls, result in classes.items():
                gap = progress_gaps(queue[cls], sorted(retirements[cls]), start, end)
                result["progress_diagnostics"] = {
                    "longest_backlogged_retirement_gap_ns": gap,
                    "retirements_in_window": len(retirements[cls]),
                    "on_time_completed_units_by_workload": (
                        dict(timely_work[cls]) if rate else None
                    ),
                }
                if rate:
                    offered = sum(result["measurement_offers"].values())
                    if offered:
                        satisfaction.append(timely_retirements[cls] / offered)
            denominator = len(satisfaction) * sum(
                value * value for value in satisfaction
            )
            progress = {
                "jain_on_time_demand_satisfaction": (
                    sum(satisfaction) ** 2 / denominator if denominator else None
                ),
                "demand_satisfaction_classes": len(satisfaction),
                "worker_busy_fraction": {
                    str(cpu): coverage(residency[cpu], start, end)
                    for cpu in (primary, peer)
                },
                "permit_transitions_per_second": len(changes) / elapsed,
                "controller_final_decision": (
                    final_controller_decision(
                        changes, windows[primary], (boundaries or [start])[-1], end
                    )
                    if policy == "adaptive"
                    else {"status": "unavailable", "reason": "fixed-policy"}
                ),
            }
        report.append(
            {
                "primary": primary,
                "peer": peer,
                "carry_in": carry_in,
                "carry_out": carry_out,
                "permit_carry_in": permit_carry_in,
                "permit_carry_out": permit_carry_out,
                "overlap_ns": overlap_ns,
                "max_running": maximum,
                "classes": classes,
                "confirmed_ready_peak": backlog_peak,
                "peak_live_permits": peak_permits,
                "limit_states": states,
                "limit_reductions": reductions,
                "policy_windows": len(windows[primary]),
                "usable_policy_windows": sum(
                    window["usable"] for window in windows[primary]
                ),
                "limit_transitions": [
                    {
                        "sequence": sequence,
                        "timestamp_ns": timestamp,
                        "limit": target,
                        "reason": reason,
                    }
                    for sequence, timestamp, _, target, reason in changes
                ],
                "scheduled_offers": offers if rate else None,
                "rejected": rejected,
                "overload": overload,
                "missed": missed,
                **({"progress_diagnostics": progress} if progress_diagnostics else {}),
            }
        )
    saturated = all(
        cls["queue_nonempty_fraction"] >= 0.99
        for core in report
        for cls in core["classes"].values()
    )
    return {
        **SCOPE,
        "mode": trial["mode"],
        "policy": policy,
        **({"placement_mode": placement} if placement else {}),
        "seconds": elapsed,
        "status": "smoke" if trial["mode"] == "smoke" else "unqualified",
        "queue_saturation_observed": saturated,
        "phase_boundaries_ns": boundaries if workload == "phase-switch" else [],
        "cores": report,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", type=Path)
    parser.add_argument(
        "--trace-sha256", required=True, help="independently recorded capture digest"
    )
    parser.add_argument("--environment", type=Path)
    parser.add_argument("--binary-sha256")
    parser.add_argument("--patch-sha256")
    parser.add_argument("--progress-diagnostics", action="store_true")
    args = parser.parse_args()
    try:
        provenance = (args.environment, args.binary_sha256, args.patch_sha256)
        require(
            not any(provenance) or all(provenance), "supply all provenance arguments"
        )
        metadata = None
        if args.environment:
            environment = list(read_rows([args.environment.read_text()]))
            require(
                len(environment) == 1 and type(environment[0]) is dict,
                "invalid environment receipt",
            )
            metadata = environment[0]
            require(
                type(metadata.get("exit_code")) is int and metadata["exit_code"] == 0,
                "trial process did not exit successfully",
            )
            require(
                metadata.get("scope") == SCOPE["scope"]
                and "release_score" in metadata
                and metadata["release_score"] is None,
                "invalid environment scope",
            )
            require(
                metadata.get("binary_sha256") == args.binary_sha256
                and metadata.get("candidate_diff_sha256") == args.patch_sha256
                and metadata.get("trace_sha256") == args.trace_sha256,
                "environment does not match the independently supplied pins",
            )

        # Parse and hash the same byte stream before emitting any result.
        summary = hashlib.sha256()
        with args.jsonl.open("rb") as capture:

            def hashed_lines():
                for line in capture:
                    summary.update(line)
                    yield line.decode("utf-8")

            result = audit(
                read_rows(hashed_lines()),
                metadata,
                progress_diagnostics=args.progress_diagnostics,
            )
        require(
            summary.hexdigest() == args.trace_sha256,
            "trace does not match the capture digest",
        )
        result["provenance_pins_matched"] = bool(args.environment)
    except (OSError, ValueError) as error:
        print(json.dumps({**SCOPE, "status": "invalid", "error": str(error)}))
        return 2
    print(json.dumps(result, indent=2, allow_nan=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
