"""Cutoff accounting for a stream of matched, individually bounded blocks."""

import hashlib
import json
from collections import Counter

from sample_design import MAX_RECORD_BYTES, P99_FLOOR, block_seeds
from evaluate import read_json


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def digest(value):
    return hashlib.sha256(encode(value).encode()).hexdigest()


def records(file):
    """Read one bounded NDJSON record at a time; a torn line is invalid."""
    while line := file.readline(MAX_RECORD_BYTES + 1):
        if len(line) > MAX_RECORD_BYTES or not line.endswith(b"\n"):
            raise ValueError("oversized or partial sample block")
        receipt = read_json(line, strict_numbers=True)
        if not isinstance(receipt, dict):
            raise ValueError("sample block must be a JSON object")
        yield receipt


def ns(value):
    if type(value) is not int or not 0 <= value < 2**63:
        raise ValueError("invalid native nanosecond timestamp")
    return value


class Latency:
    """Integer buckets; exact through 2,047 ns and then <= 1/1024 width."""

    def __init__(self):
        self.buckets = Counter()
        self.count = 0

    def add(self, value):
        shift = max(0, ns(value).bit_length() - 11)
        self.buckets[(shift, value >> shift)] += 1
        self.count += 1

    def report(self):
        result = {"count": self.count, "p99_ns": None}
        if self.count >= P99_FLOOR:
            rank = (99 * self.count + 99) // 100
            for (shift, lower), count in sorted(self.buckets.items()):
                rank -= count
                if rank <= 0:
                    result["p99_ns"] = [lower << shift, ((lower + 1) << shift) - 1]
                    break
        return result


class Population:
    def __init__(self):
        self.totals = Counter(
            dict.fromkeys(
                (
                    "offered",
                    "submitted",
                    "never_submitted",
                    "rejected",
                    "expired",
                    "failed",
                    "stopped",
                    "completed",
                    "on_time",
                    "due",
                    "deadline_failures",
                    "due_accepted",
                    "accepted_deadline_misses",
                    "accepted",
                    "accepted_after_cutoff",
                    "acceptance_timestamp_missing",
                    "acceptance_established_by_terminal",
                    "acceptance_established_by_other_boundary",
                    "cutoff_admission_unknown",
                    "decision_pending_at_cutoff",
                    "unfinished",
                    "settled_in_drain",
                    "confirmed_effect_bytes",
                    "unknown_effects",
                ),
                0,
            )
        )
        self.latency = {
            kind: Latency()
            for kind in (
                "completion",
                "settlement",
                "rejection",
                "stop_to_payload_return",
                "unfinished_age",
                "unsubmitted_age",
            )
        }
        self.oldest = None

    def observe(self, offer, row, cutoff):
        arrival, deadline = offer["offer_ns"], offer.get("deadline_ns")
        submit, accept, outcome, terminal = (
            row.get(key) for key in ("submit", "accept", "outcome", "terminal")
        )
        counts = self.totals
        counts["offered"] += 1
        due = deadline is not None and deadline <= cutoff
        success = outcome == "completed" and terminal is not None
        counts["due"] += due
        counts["deadline_failures"] += due and (not success or terminal > deadline)
        if submit is None:
            if outcome != "unsubmitted" or accept is not None or terminal is not None:
                raise ValueError("unsubmitted row has a terminal disposition")
            counts["never_submitted"] += 1
            self.latency["unsubmitted_age"].add(cutoff - arrival)
            return
        if not arrival <= ns(submit) < cutoff:
            raise ValueError("attempt outside the offer window")
        counts["submitted"] += 1
        if outcome not in (
            "completed",
            "rejected",
            "expired",
            "failed",
            "stopped",
            "pending",
        ):
            raise ValueError("invalid normalized outcome")
        if terminal is not None and ns(terminal) < submit:
            raise ValueError("terminal precedes the attempt")
        if accept is not None and ns(accept) < submit:
            raise ValueError("acceptance precedes the attempt")
        if outcome == "rejected" and accept is not None:
            raise ValueError("rejection claims acceptance")
        if outcome == "pending" and terminal is not None:
            raise ValueError("pending row claims a terminal timestamp")
        acceptance_lost = row.get("acceptance_lost") is True
        if outcome not in ("pending", "rejected") and (
            (accept is None and not acceptance_lost) or terminal is None
        ):
            raise ValueError("accepted terminal outcome lacks a lifecycle timestamp")
        if (
            accept is not None
            and terminal is not None
            and accept > terminal
            and row.get("send_return_after_delivery") is not True
        ):
            raise ValueError("acceptance follows terminal outcome")
        confirmed = ns(row.get("confirmed_effect_bytes", 0))
        if outcome == "rejected" and (confirmed or row.get("unknown_effects")):
            raise ValueError("rejection has effect evidence")
        counts["confirmed_effect_bytes"] += confirmed
        counts["unknown_effects"] += row.get("unknown_effects") is True
        stopped, returned = row.get("stop"), row.get("payload_return")
        if returned is not None:
            if terminal is None or ns(returned) < terminal or ns(stopped) > returned:
                raise ValueError("invalid stop-to-payload-return chronology")
            if returned <= cutoff:
                self.latency["stop_to_payload_return"].add(returned - stopped)
        acceptance_observed = accept is not None and accept <= cutoff
        terminal_proves_acceptance = outcome not in ("pending", "rejected") and (
            terminal is not None and terminal <= cutoff
        )
        upper = row.get("acceptance_upper_bound")
        other_proves_acceptance = (
            acceptance_lost and upper is not None and ns(upper) <= cutoff
        )
        accepted = (
            acceptance_observed or terminal_proves_acceptance or other_proves_acceptance
        )
        counts["accepted"] += accepted
        counts["acceptance_timestamp_missing"] += acceptance_lost
        counts["acceptance_established_by_terminal"] += (
            terminal_proves_acceptance and not acceptance_observed
        )
        counts["acceptance_established_by_other_boundary"] += (
            other_proves_acceptance and not terminal_proves_acceptance
        )
        counts["accepted_after_cutoff"] += accept is not None and not accepted
        counts["due_accepted"] += due and accepted
        counts["accepted_deadline_misses"] += (
            due and accepted and (not success or terminal > deadline)
        )
        if terminal is not None and terminal <= cutoff:
            counts[outcome] += 1
            latency = terminal - arrival
            if outcome == "rejected":
                self.latency["rejection"].add(latency)
            else:
                self.latency["settlement"].add(latency)
                if success:
                    counts["on_time"] += deadline is not None and terminal <= deadline
                    self.latency["completion"].add(latency)
        elif accepted:
            counts["unfinished"] += 1
            counts["settled_in_drain"] += terminal is not None
            age = cutoff - arrival
            self.oldest = age if self.oldest is None else max(self.oldest, age)
            self.latency["unfinished_age"].add(age)
        else:
            counts[
                (
                    "cutoff_admission_unknown"
                    if acceptance_lost
                    else "decision_pending_at_cutoff"
                )
            ] += 1

    def report(self, duration_ns):
        return {
            **self.totals,
            "oldest_accepted_unfinished_ns": self.oldest,
            "rates_per_second": {
                name: self.totals[name] * 1_000_000_000 / duration_ns
                for name in ("offered", "submitted", "completed", "on_time")
            },
            "latency": {name: values.report() for name, values in self.latency.items()},
        }


def match_pair(fixed, candidate, geometry, master, pair, blocks):
    """Consume matched rows incrementally. Never replace or silently drop blocks."""
    if not 0 < blocks <= geometry["blocks_per_arm"]:
        raise ValueError("block count exceeds planned arm")
    populations = ({}, {})
    lifecycle = (Latency(), Latency())
    problems = (Counter(), Counter())
    windows = [0, 0]
    sizes = [0, 0]
    scheduled_offers = [0, 0]
    uncaptured_offers = [0, 0]
    peak_record_bytes = [0, 0]
    binaries = [None, None]
    lag_counts = ({}, {})
    quarters = ([Counter() for _ in range(4)], [Counter() for _ in range(4)])
    controls = [None, None]
    effective_modes = [None, None]
    resource_limits = [None, None]
    starts = [None, None]
    ends = [None, None]
    all_ledgers = hashlib.sha256()
    position = 0
    policy_fixture = geometry["fixture"] in (
        "scan",
        "file",
        "cancel",
        "memory",
        "shutdown",
    )
    expected_order = ["fixed", "candidate"] if pair % 2 == 0 else ["candidate", "fixed"]
    for position, (seed, left, right) in enumerate(
        zip(block_seeds(master, pair, blocks), fixed, candidate, strict=True), start=1
    ):
        for side, arm, receipt in ((0, "fixed", left), (1, "candidate", right)):
            if (
                receipt["fixture"] != geometry["fixture"]
                or receipt["load"] != geometry["load"]
                or receipt["control"]["cache"] != geometry["cache"]
                or receipt["control"]["working_set"] != geometry["working_set"]
                or receipt["pair"] != pair
                or receipt["arm"] != arm
                or receipt["order"] != expected_order
                or receipt["block"] != position - 1
                or receipt["seed"] != seed
                or receipt["ledger_sha256"] != digest(receipt["ledger"])
            ):
                raise ValueError(
                    f"{arm} block discontinuity or input mismatch at {position - 1}"
                )
            record_size = len(encode(receipt)) + 1
            binary = receipt["binary_sha256"]
            if receipt["control"].get("policy_evidence_version") == 1 and (
                not isinstance(binary, str)
                or len(binary) != 64
                or any(letter not in "0123456789abcdef" for letter in binary)
            ):
                raise ValueError(f"{arm} has invalid native binary provenance")
            if binaries[side] not in (None, binary):
                raise ValueError(f"{arm} changed native binary within a paired arm")
            binaries[side] = binary
            settings = (receipt["control"], receipt.get("requested"))
            if controls[side] not in (None, settings):
                raise ValueError(f"{arm} changed fixture controls within a paired arm")
            controls[side] = settings
            effective = receipt.get("effective")
            policy_limits = receipt.get("resources", {}).get("resource_limits")
            if policy_limits is not None:
                if resource_limits[side] not in (None, policy_limits):
                    raise ValueError(
                        f"{arm} changed native resource limits within its arm"
                    )
                resource_limits[side] = policy_limits
            valid_mode = receipt["status"] != "backend-fallback"
            if policy_fixture:
                valid_mode = (
                    receipt["status"] == "captured" and policy_limits is not None
                )
                if receipt["status"] == "captured" and policy_limits is None:
                    problems[side]["legacy-native-policy-unavailable"] += 1
            if effective is not None and valid_mode:
                if effective_modes[side] not in (None, effective):
                    raise ValueError(
                        f"{arm} changed effective mode within the paired arm"
                    )
                effective_modes[side] = effective
            start = receipt.get("started_monotonic_ns")
            end = receipt.get("finished_monotonic_ns")
            if start is not None:
                if ends[side] is not None and start < ends[side]:
                    raise ValueError(f"{arm} blocks overlap or moved backward")
                if starts[side] is None:
                    starts[side] = ns(start)
                ends[side] = ns(end)
            sizes[side] += record_size
            peak_record_bytes[side] = max(peak_record_bytes[side], record_size)
            if (
                sizes[side] > blocks * geometry["max_record_bytes"]
                or record_size > geometry["max_record_bytes"]
            ):
                raise ValueError(f"{arm} capture exceeded the bounded block budget")
            offers, rows = receipt["ledger"]["offers"], receipt["rows"]
            ledger = receipt["ledger"]
            cutoff = ns(
                ledger["cutoff_ns"] if "cutoff_ns" in ledger else ledger["window_ns"]
            )
            if (
                not 0 < cutoff <= geometry["cutoff_ns"]
                or len(offers) > geometry["offers_per_block"]
            ):
                raise ValueError("offer window or count exceeds the planned block")
            if (cutoff, len(offers)) != (
                geometry["cutoff_ns"],
                geometry["offers_per_block"],
            ):
                problems[side]["scaled-development-geometry"] += 1
            windows[side] += cutoff
            scheduled = sum(ns(offer["offer_ns"]) < cutoff for offer in offers)
            scheduled_offers[side] += scheduled
            if receipt["status"] != "captured":
                problems[side][receipt["status"]] += 1
                if not rows:
                    uncaptured_offers[side] += scheduled
                    continue
            if receipt.get("resource_summary_mismatch") is True:
                problems[side]["resource-summary-mismatch"] += 1
            if (
                geometry["fixture"] == "scan"
                and "raw" in receipt
                and ("cache_preparation" not in receipt["raw"])
            ):
                problems[side]["legacy-scan-cache-unavailable"] += 1
            lags = []
            admission_lags = []
            stop_lags = []
            quarter = quarters[side][4 * (position - 1) // blocks]
            quarter["blocks"] += 1
            for index, (offer, row) in enumerate(zip(offers, rows, strict=True)):
                if not (offer["id"] == row["id"] == index):
                    raise ValueError(
                        "missing, duplicated or misordered authoritative ID"
                    )
                if ns(offer["offer_ns"]) >= cutoff:
                    # Offers scheduled after a deliberate early cutoff are
                    # preserved in the ledger but outside the risk set.
                    if (
                        row["outcome"] != "unsubmitted"
                        or row.get("arrival") is not None
                    ):
                        raise ValueError("observed work scheduled outside the cutoff")
                    continue
                name = row["population"]
                if name not in geometry["populations"] and not (
                    geometry["fixture"] == "shutdown" and name == "unknown/work"
                ):
                    raise ValueError(f"unplanned population: {name}")
                observed = row.get("arrival", row.get("submit"))
                if observed is not None:
                    if not offer["offer_ns"] <= ns(observed) < cutoff:
                        raise ValueError("arrival outside the offer window")
                    lags.append(observed - offer["offer_ns"])
                if row.get("submit") is not None:
                    if observed is None or observed > row["submit"]:
                        raise ValueError("admission without a published arrival")
                    admission_lags.append(row["submit"] - offer["offer_ns"])
                else:
                    problems[side]["unsubmitted-offer"] += 1
                populations[side].setdefault(name, Population()).observe(
                    offer, row, cutoff
                )
                if row.get("stop") is not None and row["stop"] < cutoff:
                    planned_stop = ns(offer["stop_ns"])
                    if row["stop"] < planned_stop:
                        raise ValueError("cancellation preceded its scheduled request")
                    stop_lags.append(row["stop"] - planned_stop)
                quarter[f"{name}:offered"] += 1
                if row["outcome"] == "completed" and row["terminal"] <= cutoff:
                    quarter[f"{name}:completed"] += 1
                if (
                    row.get("payload_return") is not None
                    and row["payload_return"] <= cutoff
                ):
                    quarter[f"{name}:payload_returned"] += 1
            for label, delays in (
                ("producer", lags),
                ("admission", admission_lags),
                ("stop", stop_lags),
            ):
                totals = lag_counts[side].setdefault(label, Counter())
                totals["observations"] += len(delays)
                totals["above_250us"] += sum(lag > 250_000 for lag in delays)
                if sum(lag > 250_000 for lag in delays) * 100 > len(delays):
                    totals["blocks_above_gate"] += 1
            if receipt.get("quiescence_ns") is not None:
                lifecycle[side].add(receipt["quiescence_ns"])
        if (
            left["ledger_sha256"] != right["ledger_sha256"]
            or left["control"] != right["control"]
        ):
            raise ValueError(f"unmatched paired block inputs at {position - 1}")
        if left["control"].get("policy_evidence_version") == 1:
            if left["binary_sha256"] != right["binary_sha256"]:
                raise ValueError("paired policies used different native binaries")
            if all(limits is not None for limits in resource_limits) and (
                resource_limits[0] != resource_limits[1]
            ):
                raise ValueError(
                    "paired policies changed unrelated native resource limits"
                )
        all_ledgers.update(bytes.fromhex(left["ledger_sha256"]))
    if position != blocks:
        raise ValueError("incomplete sample block stream")
    first, second = (0, 1) if pair % 2 == 0 else (1, 0)
    if (
        ends[first] is not None
        and starts[second] is not None
        and ends[first] > starts[second]
    ):
        raise ValueError("native arms overlap or executed in the wrong order")

    result = {}
    for side, arm in enumerate(("fixed", "candidate")):
        metrics = {
            name: values.report(windows[side])
            for name, values in populations[side].items()
        }
        for label, totals in lag_counts[side].items():
            if totals["above_250us"] * 100 > totals["observations"]:
                problems[side][f"{label}-lag-p99"] = totals["above_250us"]
        wall = None if starts[side] is None else ends[side] - starts[side]
        if wall is not None and wall > geometry["max_arm_wall_s"] * 10**9:
            problems[side]["arm-wall-budget"] += 1
        for name, planned in geometry["populations"].items():
            if "expected_per_arm" not in planned:
                continue
            if name == "quiescence":
                support = lifecycle[side].count
            else:
                timing = (
                    "stop_to_payload_return"
                    if geometry["fixture"] == "cancel" and name != "background"
                    else "completion"
                )
                support = (
                    metrics.get(name, {})
                    .get("latency", {})
                    .get(timing, {})
                    .get("count", 0)
                )
            if support < P99_FLOOR:
                problems[side][f"insufficient-p99:{name}"] = support
        result[arm] = {
            "problems": dict(problems[side]),
            "duration_ns": windows[side],
            "observed_wall_ns": wall,
            "classes": metrics,
            "quiescence": lifecycle[side].report(),
            "chronological_quarters": [dict(item) for item in quarters[side]],
            "lag_quality": {
                kind: dict(totals) for kind, totals in lag_counts[side].items()
            },
            "capture_bytes": sizes[side],
            "peak_block_bytes": peak_record_bytes[side],
            "scheduled_offers": scheduled_offers[side],
            "uncaptured_offers": uncaptured_offers[side],
        }
    if all(mode is not None for mode in effective_modes):
        fixed_mode, candidate_mode = effective_modes
        if fixed_mode.keys() != candidate_mode.keys():
            raise ValueError("effective arm settings have different dimensions")
        changes = [
            key for key, value in fixed_mode.items() if candidate_mode[key] != value
        ]
        if len(changes) > 1:
            raise ValueError("comparison changes more than one effective mode")
        contrast = changes[0] if changes else None
        comparison_reason = None if changes else "arms have no effective contrast"
    else:
        contrast = None
        comparison_reason = "effective arm evidence is incomplete"
    return {
        "pair": pair,
        "order": expected_order,
        "blocks_per_arm": blocks,
        "ledger_sequence_sha256": all_ledgers.hexdigest(),
        "effective_modes": dict(
            zip(("fixed", "candidate"), effective_modes, strict=True)
        ),
        "resource_limits": dict(
            zip(("fixed", "candidate"), resource_limits, strict=True)
        ),
        "contrast": contrast,
        "comparison_reason": comparison_reason,
        "status": (
            "inconclusive"
            if comparison_reason
            or any(problems)
            or blocks != geometry["blocks_per_arm"]
            else "observed-unqualified"
        ),
        "arms": result,
    }
