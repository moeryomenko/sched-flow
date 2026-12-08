#!/usr/bin/env python3
"""Score one frozen benchmark case/load from existing captures, offline."""

import argparse
import json
import math
from decimal import Decimal, InvalidOperation
from fractions import Fraction
from pathlib import Path
from statistics import median

from captures import (
    COSTS,
    TAIL_FLOORS,
    UNDEFINED_DENOMINATOR,
    adapt,
    decode_json,
    natural,
    read_source,
    require,
    resource_metrics,
    same,
    summarize,
)
from whole_arms import ADAPTERS as BLOCK_ADAPTERS
from whole_arms import applicable, load_whole_pair, validate_descriptor
from whole_arm_descriptor import synthetic_window

ORDERS = ("fixed-first", "candidate-first")
ARMS = ("fixed", "candidate")
# Orient every effect so that values above the boundary are worse.
GUARDRAILS = {
    "rejection": ("increase", Fraction(1, 200)),
    "deadline_failure": ("increase", Fraction(1, 200)),
    "unfinished": ("increase", Fraction(1, 200)),
    "oldest_age_ns": ("increase", 1_000_000),
    "throughput": ("minimum_ratio", Fraction(98, 100)),
    "goodput": ("minimum_ratio", Fraction(98, 100)),
    "p99": ("maximum_ratio", Fraction(105, 100)),
    "cpu_seconds_per_on_time": ("maximum_ratio", Fraction(105, 100)),
    "peak_retained_bytes": ("maximum_ratio", Fraction(105, 100)),
    "incremental_peak_rss_bytes": ("maximum_ratio", Fraction(105, 100)),
}
CLASS_METRICS = tuple(metric for metric in GUARDRAILS if metric not in COSTS)
INVALID_CAPTURE_ERRORS = (
    OSError,
    ValueError,
    KeyError,
    TypeError,
    IndexError,
    AttributeError,
)


def compare_metric(
    metric, pairs, *, absolute=None, objective=False, alpha=Fraction(1, 20)
):
    """Use a two-sided exact sign interval for the median paired effect."""
    mode, threshold = GUARDRAILS[metric]
    if objective:
        threshold = Fraction(90, 100)
    if mode != "increase" and any(
        fixed in (0, UNDEFINED_DENOMINATOR) for fixed, _ in pairs
    ):
        if absolute is not None and not objective:
            mode = "minimum_absolute" if mode == "minimum_ratio" else "maximum_absolute"
            threshold = absolute
    effects = []
    for fixed, candidate in pairs:
        if candidate is None or candidate == UNDEFINED_DENOMINATOR or fixed is None:
            continue
        if mode == "increase" and fixed is not None:
            effects.append(candidate - fixed)
        elif mode.endswith("_absolute"):
            effects.append(candidate)
        elif mode.endswith("_ratio") and fixed not in (0, UNDEFINED_DENOMINATOR):
            effects.append(Fraction(candidate) / fixed)
    report = {
        "status": "inconclusive",
        "mode": mode,
        "threshold": threshold,
        "pairs": len(pairs),
        "observed_pairs": len(effects),
        "boundary_confidence": 1 - alpha,
        "interval": None,
        "median": median(effects) if effects else None,
    }
    if mode.endswith("_absolute"):
        report["threshold_exact"] = str(threshold)
    if len(effects) != len(pairs) or not effects:
        return report | {"reason": "one or more matched pairs lack a supported effect"}
    n = len(effects)
    tail = rank = 0
    for k in range(n // 2):
        tail += math.comb(n, k)
        if Fraction(2 * tail, 2**n) > alpha:
            break
        rank = k + 1
    if not rank:
        return report | {"reason": "too few independent pairs for a finite interval"}
    ordered = sorted(effects)
    lower, upper = ordered[rank - 1], ordered[-rank]
    if mode.startswith("minimum"):
        lower, upper = -upper, -lower
        threshold = -threshold
    if upper <= threshold:
        report["status"] = "pass"
    elif lower > threshold:
        report["status"] = "fail"
    else:
        report["reason"] = "paired interval crosses the decision boundary"
    report["interval"] = [ordered[rank - 1], ordered[-rank]]
    return report


def class_metrics(population):
    count = population["unfinished"]
    return {
        "rejection": population["rejection_fraction"],
        "deadline_failure": population["all_offer_deadline_failure_fraction"],
        "unfinished": population["unfinished_fraction"],
        "oldest_age_ns": (
            population["unfinished_age_ns"]["max"]
            if count
            else 0 if population["offered"] else None
        ),
        "throughput": population["completed_per_second"],
        "goodput": population["on_time_per_second"],
        "p99": population["offer_to_completion_ns"]["p99"],
    }


def arm_report(capture, plan):
    grouped = {kind: [] for kind in plan["classes"]}
    for offer, event in capture.rows:
        grouped.setdefault(offer.kind, []).append((offer, event))
    overall = summarize(
        capture.rows, capture.cutoff, success_known=capture.success_known
    )
    overall.update(capture.stage_timings.get("@run", {}))
    populations = {
        kind: summarize(rows, capture.cutoff, success_known=capture.success_known)
        | capture.stage_timings.get(kind, {})
        for kind, rows in grouped.items()
    }
    lags = {
        kind: sum(
            event.submit is not None and event.submit - offer.arrival > 250_000
            for offer, event in rows
        )
        for kind, rows in grouped.items()
    }
    late_offers = sum(lags.values())
    invalid, hard, missing = [], [], []
    if capture.losses is None:
        missing.append("trace loss count unavailable")
    elif capture.losses:
        invalid.append("trace lost records")
    if overall["never_submitted"]:
        invalid.append("offers never submitted")
    if late_offers * 100 > overall["submitted"]:
        invalid.append("producer-lag p99 above 250000 ns")
    if grouped.keys() != set(plan["classes"]):
        missing.append("unexpected class in the raw ledger")
    if capture.drain_ns is None or capture.outstanding_after_drain is None:
        missing.append("bounded drain or exact end-of-drain obligations unavailable")
    if capture.drain_ns is not None and capture.drain_ns > plan["drain_budget_ns"]:
        hard.append("drain exceeded the fixture budget")
    if capture.outstanding_after_drain:
        hard.append("accepted obligations remained after drain")
    budget = plan["capacity_bytes"]
    if capture.resources.get("peak_charge_bytes") is None:
        missing.append("exact peak capacity charge unavailable")
    # Each scoped peak bounds global charge on its own. Peaks need not be
    # concurrent, and cannot be substituted for exact comparative counters.
    scopes = (capture.resources, *capture.resources.get("by_class", {}).values())
    if any(
        value > budget
        for scope in scopes
        for key in (
            "peak_charge_bytes",
            "sampled_peak_charge_bytes",
            "peak_retained_bytes",
            "sampled_peak_retained_bytes",
        )
        if (value := scope.get(key)) is not None
    ):
        hard.append("capacity charge exceeded the fixture limit")

    metrics = {}
    for kind, population in populations.items():
        metrics[kind] = class_metrics(population)
        population["producer_lag_above_250us"] = lags[kind]
        if lags[kind] * 100 > population["submitted"]:
            invalid.append(f"{kind}: producer-lag p99 above 250000 ns")
        if population["pending_admission"] and any(
            not event.admission_known for _, event in grouped[kind]
        ):
            for name in ("unfinished", "oldest_age_ns"):
                metrics[kind][name] = None
        if not population["completed"]:
            missing.append(f"{kind}: no observed useful completion before cutoff")
        wait = population["offer_to_retirement_ns"]
        if not wait["n"] or population["retirement_unobserved"]:
            missing.append(
                f"{kind}: complete retirement progress observation unavailable"
            )
        if (
            kind in plan["progress_budget_ns"]
            and wait["max"] is not None
            and wait["max"] > plan["progress_budget_ns"][kind]
        ):
            hard.append(f"{kind}: offer-to-retirement age exceeded the progress bound")
        if len(plan["classes"]) > 1:
            attributed = capture.resources.get("by_class", {}).get(kind, {})
            metrics[kind].update(resource_metrics(attributed, population["on_time"]))
    metrics["@run"] = resource_metrics(capture.resources, overall["on_time"])
    return {
        "cutoff_ns": capture.cutoff,
        "overall": overall,
        "by_class": populations,
        "drain_ns": capture.drain_ns,
        "outstanding_after_drain": capture.outstanding_after_drain,
        "lost_records": capture.losses,
        "producer_lag_above_250us": late_offers,
        "resources": capture.resources,
        "native_observations": capture.native_observations,
        "effective_arm": capture.effective_arm,
        "matched_settings": capture.matched_settings,
        "metrics": metrics,
        "quality_reasons": invalid,
        "hard_failures": hard,
        "unavailable": missing + capture.limitations,
    }


def identifier(value, name):
    require(
        isinstance(value, str) and value and not value.startswith("@"),
        f"invalid {name}",
    )
    return value


def digest(value, name):
    require(
        isinstance(value, str)
        and len(value) == 64
        and all(char in "0123456789abcdef" for char in value),
        f"invalid {name} SHA-256",
    )
    return value


def validate_plan(plan):
    require(plan["format"] == "paired-score-plan-v1", "unknown plan format")
    for name in ("case", "load"):
        identifier(plan[name], name)
    require(
        plan["adapter"]
        in (
            "synthetic",
            "native-scan",
            "native-cpu",
            "native-io",
            "native-pressure",
            *BLOCK_ADAPTERS,
        ),
        "unknown capture adapter",
    )
    classes = plan["classes"]
    require(isinstance(classes, list) and classes, "declare the required classes")
    require(
        len({identifier(kind, "class") for kind in classes}) == len(classes),
        "duplicate class",
    )
    for name in ("drain_budget_ns", "capacity_bytes"):
        natural(plan[name], name)
    whole_arms = plan["adapter"] in BLOCK_ADAPTERS
    if plan["adapter"] == "synthetic":
        synthetic_window(plan)
    elif not whole_arms:
        require(
            natural(plan["window_ns"], "window_ns") > 0, "window_ns must be positive"
        )
    counts = plan["offers_per_class"]
    require(counts.keys() == set(classes), "declare the offer count for every class")
    for kind, count in counts.items():
        natural(count, f"{kind} offer count")
    require(sum(counts.values()) > 0, "declare at least one in-window offer")
    require(plan["settings"] is not None, "declare effective fixture settings")
    progress = plan["progress_budget_ns"]
    require(
        progress.keys() == set(classes),
        "declare a progress bound for every required class",
    )
    for kind, limit in progress.items():
        natural(limit, f"{kind} progress budget")
    contrast = plan["contrast"]
    require(
        contrast.keys() in (set(ARMS), {*ARMS, "field"}),
        "declare one explicit contrast",
    )
    require(
        not same(contrast["fixed"], contrast["candidate"]), "contrast arms must differ"
    )
    if plan["adapter"] == "native-cpu":
        require(
            contrast.get("field") in ("admission", "prefetch", "cache", "load"),
            "unknown CPU contrast",
        )
    elif whole_arms:
        identifier(contrast["field"], "effective contrast field")
    else:
        require(
            "field" not in contrast, "scalar arm adapter does not take a contrast field"
        )
    objective = plan["objective"]
    kind, targets = objective["kind"], objective["targets"]
    require(
        isinstance(targets, list)
        and all(isinstance(target, str) for target in targets),
        "invalid objective targets",
    )
    require(len(targets) == len(set(targets)), "duplicate objective target")
    require(
        (kind == "guardrails" and not targets)
        or (kind == "latency" and targets and set(targets) <= set(classes))
        or (kind == "cost" and len(targets) == 1 and targets[0] in COSTS[:2]),
        "invalid predeclared objective",
    )
    for scope, limits in plan["absolute"].items():
        allowed = (
            COSTS
            if scope == "@run"
            else (
                ("throughput", "goodput", "p99", *COSTS)
                if len(classes) > 1
                else ("throughput", "goodput", "p99")
            )
        )
        require(
            scope in {*classes, "@run"} and limits.keys() <= set(allowed),
            "inapplicable absolute limit",
        )
        for name, value in limits.items():
            require(
                type(value) in (Decimal, float, int)
                and math.isfinite(value)
                and value >= 0,
                f"invalid absolute limit for {name}",
            )
            if isinstance(value, Decimal):
                require(
                    abs(value.as_tuple().exponent) <= 1024,
                    f"unsupported decimal scale for {name}",
                )

    primary, reserve = plan["primary"], plan["reserve"]
    require(
        isinstance(primary, list) and len(primary) >= 5,
        "declare at least five independent pairs",
    )
    require(isinstance(reserve, list), "reserve must be a list")
    ids, seeds, traces = set(), set(), set()
    descriptors = []
    for slot in primary + reserve:
        slot_id = identifier(slot["id"], "pair ID")
        seed = natural(slot["seed"], "seed")
        trace = digest(slot["ledger_sha256"], "ledger")
        require(slot["order"] in ORDERS, "unknown arm order")
        require(
            slot_id not in ids and seed not in seeds and trace not in traces,
            "pair IDs, seeds and ledgers must each be unique",
        )
        ids.add(slot_id)
        seeds.add(seed)
        traces.add(trace)
        if whole_arms:
            descriptors.append(validate_descriptor(slot, plan))
    if descriptors:
        common = ("geometry", "controls", "build", "arms")
        require(
            all(
                all(same(item[key], descriptors[0][key]) for key in common)
                for item in descriptors
            ),
            "whole-arm slots change frozen geometry, controls, build or arms",
        )
        require(
            len({item["pair"] for item in descriptors}) == len(descriptors),
            "repeated whole-arm pair coordinate",
        )
        fixture = descriptors[0]["geometry"]["fixture"]
        require(
            all(
                applicable(fixture, scope, metric)
                for scope, limits in plan["absolute"].items()
                for metric in limits
            ),
            "inapplicable absolute limit",
        )
        require(
            objective["kind"] != "latency"
            or all(applicable(fixture, scope, "p99") for scope in targets),
            "inapplicable latency objective",
        )
    require(
        all(a["order"] != b["order"] for a, b in zip(primary, primary[1:])),
        "primary arm order must alternate",
    )
    require(
        len({slot["order"] for slot in reserve}) == len(reserve),
        "at most one predeclared reserve per order",
    )


def validate_research_adaptive(plan):
    require(
        plan["adapter"] == "native-cpu"
        and plan["contrast"]
        == {"field": "prefetch", "fixed": "next", "candidate": "adaptive-next"},
        "adaptive prefetch research requires next versus adaptive-next native arms",
    )


def load_pair(slot, receipt, plan, directory, *, research_adaptive=False):
    if research_adaptive:
        validate_research_adaptive(plan)
    report = {
        "id": slot["id"],
        "order": slot["order"],
        "seed": slot["seed"],
        "ledger_sha256": slot["ledger_sha256"],
        "status": "missing",
        "reasons": [],
        "arms": {},
    }
    if plan["adapter"] in BLOCK_ADAPTERS:
        return load_whole_pair(
            report,
            slot["arm_descriptor"],
            receipt,
            plan,
            directory,
            INVALID_CAPTURE_ERRORS,
        )
    if receipt is None:
        report["reasons"].append("no receipt for planned slot")
        return report
    try:
        report["ledger_path"] = receipt["ledger"]
        require(
            receipt["order"] == slot["order"],
            "receipt arm order differs from frozen slot",
        )
        ledger_bytes, ledger_hash = read_source(directory / receipt["ledger"])
        report["observed_ledger_sha256"] = ledger_hash
        ledger = decode_json(ledger_bytes)
        require(
            ledger_hash == slot["ledger_sha256"], "ledger bytes differ from frozen slot"
        )
        require(
            same(ledger["seed"], slot["seed"]), "ledger seed differs from frozen slot"
        )
    except INVALID_CAPTURE_ERRORS as error:
        return report | {"status": "invalid", "reasons": [str(error)]}
    for arm in ARMS:
        source = receipt.get(arm)
        if source is None:
            report["reasons"].append(f"{arm}: capture unavailable")
            continue
        try:
            capture_report = {
                "path": source["path"],
                "expected_sha256": source["sha256"],
            }
            report["arms"][arm] = capture_report
            capture_bytes, actual = read_source(directory / source["path"])
            capture_report["sha256"] = actual
            raw = decode_json(capture_bytes)
            require(
                actual == digest(source["sha256"], "capture"),
                "capture byte hash differs from receipt",
            )
            capture = adapt(
                plan["adapter"],
                ledger,
                ledger_hash,
                raw,
                research_adaptive=research_adaptive,
            )
            capture_report.update(arm_report(capture, plan))
            contrast = plan["contrast"]
            field = contrast.get("field")
            effective = capture.effective_arm
            require(
                same(effective if field is None else effective[field], contrast[arm]),
                "effective contrast differs from plan",
            )
            observed_settings = capture.matched_settings
            if field is not None:
                observed_settings = observed_settings | {
                    "invariant_modes": {
                        key: value for key, value in effective.items() if key != field
                    }
                }
            require(
                same(observed_settings, plan["settings"]),
                "fixture settings differ from plan",
            )
            require(capture.cutoff == plan["window_ns"], "cutoff differs from plan")
            counts = {
                kind: item["offered"]
                for kind, item in capture_report["by_class"].items()
            }
            require(
                counts == plan["offers_per_class"],
                "in-window class offer counts differ from plan",
            )
            require(
                capture.contrast_observed,
                "expected effective contrast was not observed",
            )
            capture_report["matched"] = True
        except INVALID_CAPTURE_ERRORS as error:
            report["reasons"].append(f"{arm}: {error}")
    arms = report["arms"]
    if report["reasons"]:
        return report | {"status": "invalid"}
    left, right = (arms[arm] for arm in ARMS)
    if left["sha256"] == right["sha256"]:
        return report | {
            "status": "invalid",
            "reasons": ["arms share the same receipt bytes"],
        }
    if any(item["quality_reasons"] for item in arms.values()):
        return report | {
            "status": "invalid",
            "replaceable": not any(item["hard_failures"] for item in arms.values()),
            "reasons": [
                f"{arm}: {reason}"
                for arm, item in arms.items()
                for reason in item["quality_reasons"]
            ],
        }
    if any(item["lost_records"] is None for item in arms.values()):
        return report | {
            "status": "unqualified",
            "reasons": ["joint trace-loss gate unavailable"],
        }
    return report | {"status": "observed"}


def score(plan, receipts, directory, *, research_adaptive=False):
    validate_plan(plan)
    if research_adaptive:
        validate_research_adaptive(plan)
    require(receipts["format"] == "paired-score-receipts-v1", "unknown receipts format")
    received = receipts["pairs"]
    allowed = {slot["id"] for slot in plan["primary"] + plan["reserve"]}
    require(received.keys() <= allowed, "receipts contain an undeclared slot")
    primary, reserve = [
        [
            load_pair(
                slot,
                received.get(slot["id"]),
                plan,
                directory,
                research_adaptive=research_adaptive,
            )
            for slot in plan[group]
        ]
        for group in ("primary", "reserve")
    ]
    whole_arms = plan["adapter"] in BLOCK_ADAPTERS
    fixture = None
    if whole_arms:

        def exclude(pair, reason, *, independence=False):
            pair["reasons"].append(reason)
            if independence:
                pair["independence"] = "unsupported"
            if pair["status"] != "missing":
                pair["replaceable"] = False
            if pair["status"] == "observed":
                pair["status"] = "unqualified"

        fixture = plan["primary"][0]["arm_descriptor"]["geometry"]["fixture"]
        effective = {}
        observed_settings = {}
        owners = {}
        overlapping = set()
        execution = []
        for pair in primary + reserve:
            work = pair["arm_descriptor"]["effective_work_sha256"]
            effective.setdefault(work, []).append(pair)
            for block in pair.pop("_effective_blocks", ()):
                previous = owners.setdefault(block, pair["id"])
                if previous != pair["id"]:
                    overlapping.update((previous, pair["id"]))
            for arm in pair["arms"].values():
                if (
                    arm.get("matched")
                    and arm.get("invariant_native_settings") is not None
                ):
                    observed_settings.setdefault(
                        json.dumps(arm["invariant_native_settings"], sort_keys=True), []
                    ).append(pair)
            if len(pair["arms"]) == 2 and all(
                arm.get("matched") for arm in pair["arms"].values()
            ):
                execution.append(
                    (
                        min(
                            arm["started_monotonic_ns"] for arm in pair["arms"].values()
                        ),
                        max(
                            arm["finished_monotonic_ns"]
                            for arm in pair["arms"].values()
                        ),
                        pair["id"],
                    )
                )
        simultaneous = set()
        frontier, owner = 0, None
        for start, end, slot_id in sorted(execution):
            if start < frontier:
                simultaneous.update((owner, slot_id))
            if end > frontier:
                frontier, owner = end, slot_id
        for group in effective.values():
            if len(group) > 1:
                for pair in group:
                    exclude(
                        pair,
                        "duplicate effective work across preregistered pairs",
                        independence=True,
                    )
        for pair in primary + reserve:
            if pair["id"] in simultaneous:
                exclude(pair, "pair execution intervals overlap", independence=True)
            if pair["id"] in overlapping:
                exclude(
                    pair,
                    "an effective block was reused across pairs",
                    independence=True,
                )
        if len(observed_settings) > 1:
            for pair in primary + reserve:
                if pair["status"] != "missing":
                    exclude(pair, "effective native settings changed across pairs")
    selected = primary.copy()
    for extra in reserve:
        if extra["status"] == "missing":
            continue
        eligible = [
            index
            for index, pair in enumerate(selected)
            if pair["order"] == extra["order"] and pair.get("replaceable")
        ]
        if not eligible:
            extra["reasons"].append("no eligible invalid primary of the same order")
        elif extra["status"] == "observed":
            index = eligible[0]
            extra["replaces"] = selected[index]["id"]
            selected[index] = extra
    hard_failures = [
        {"pair": pair["id"], "arm": arm, "reason": reason}
        for pair in primary + reserve
        for arm, report in pair["arms"].items()
        if report.get("matched")
        for reason in report.get("hard_failures", [])
    ]

    def compare(scope, metric, *, objective=False, alpha=Fraction(1, 20)):
        if whole_arms and not applicable(fixture, scope, metric):
            return {
                "status": "inapplicable",
                "reason": "metric does not apply to this fixture population",
            }
        values = [
            (
                tuple(
                    pair["arms"][arm]["metrics"].get(scope, {}).get(metric)
                    for arm in ARMS
                )
                if pair["status"] == "observed"
                else (None, None)
            )
            for pair in selected
        ]
        # A missing fixed *capture* cannot trigger the absolute fallback.
        bounded = all(pair["status"] == "observed" for pair in selected)
        absolute = (
            Fraction(str(plan["absolute"][scope][metric]))
            if (bounded and metric in plan["absolute"].get(scope, {}))
            else None
        )
        return compare_metric(
            metric, values, absolute=absolute, objective=objective, alpha=alpha
        )

    class_guards = GUARDRAILS if len(plan["classes"]) > 1 else CLASS_METRICS
    comparisons = {
        scope: {metric: compare(scope, metric) for metric in metrics}
        for scope, metrics in [(kind, class_guards) for kind in plan["classes"]]
        + [("@run", COSTS)]
    }
    if fixture == "shutdown":
        comparisons["@lifecycle"] = {"p99": compare("@lifecycle", "p99")}
    goal = plan["objective"]
    objectives = {}
    if goal["targets"]:
        alpha = Fraction(1, 20 * len(goal["targets"]))
        for target in goal["targets"]:
            scope, metric = (
                (target, "p99") if goal["kind"] == "latency" else ("@run", target)
            )
            objectives[target] = compare(scope, metric, objective=True, alpha=alpha)
    guards = {
        item["status"]
        for metrics in comparisons.values()
        for item in metrics.values()
        if item["status"] != "inapplicable"
    }
    goals = {item["status"] for item in objectives.values()}
    incomplete = any(
        report.get("unavailable")
        for pair in selected
        for report in pair["arms"].values()
    )
    status = "inconclusive"
    if hard_failures or "fail" in guards or goals == {"fail"}:
        status = "fail"
    elif guards == {"pass"} and (not objectives or "pass" in goals) and not incomplete:
        status = "pass"
    result = {
        "format": "paired-score-report-v1",
        "case": plan["case"],
        "load": plan["load"],
        "adapter": plan["adapter"],
        "status": status,
        "release_status": "inconclusive",
        "release_reason": "accepted adapters provide development or synthetic evidence only",
        "tail_floors": TAIL_FLOORS,
        "primary": primary,
        "reserve": reserve,
        "selected": [pair["id"] for pair in selected],
        "hard_failures": hard_failures,
        "comparisons": comparisons,
        "objective": goal | {"comparisons": objectives},
    }
    if whole_arms:
        result["qualification"] = {
            "format": "paired-score-cell-qualification-v1",
            "case": plan["case"],
            "load": plan["load"],
            "geometry": plan["primary"][0]["arm_descriptor"]["geometry"],
            "build": plan["primary"][0]["arm_descriptor"]["build"],
            "comparison_status": status,
            "release_status": "inconclusive",
            "evidence_kind": (
                "native-development"
                if plan["adapter"] == "native-blocks"
                else "synthetic"
            ),
            "required_release_evidence": [
                "owner-authorized reservation and calibrated operating point",
                "independently authenticated clean candidate build and fresh full-arm cohorts",
                "custodied native dispatch and capture provenance",
            ],
            "attempts": [
                {
                    "id": pair["id"],
                    "descriptor_sha256": pair["ledger_sha256"],
                    "ordered_ledgers_sha256": pair["arm_descriptor"][
                        "ledger_sequence_sha256"
                    ],
                    "effective_work_sha256": pair["arm_descriptor"][
                        "effective_work_sha256"
                    ],
                    "order": pair["order"],
                    "status": pair["status"],
                    "arms": {
                        arm: {
                            "sha256": observation.get("sha256"),
                            "observations": observation.get("metric_observations"),
                        }
                        for arm, observation in pair["arms"].items()
                    },
                }
                for pair in primary + reserve
            ],
        }
    if research_adaptive:
        result["research_profile"] = "adaptive-prefetch-v1"
        result["release_reason"] = (
            "adaptive prefetch comparisons are development evidence only"
        )
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    parser.add_argument("receipts", type=Path)
    parser.add_argument(
        "--plan-sha256", help="plan digest supplied independently of the receipts"
    )
    args = parser.parse_args(argv)
    try:
        plan_bytes, plan_hash = read_source(args.plan)
        receipts_bytes, receipts_hash = read_source(args.receipts)
        plan = decode_json(plan_bytes)
        receipts = decode_json(receipts_bytes)
        if args.plan_sha256 is not None:
            require(
                plan_hash == digest(args.plan_sha256, "independent plan"),
                "plan differs from independent pin",
            )
        require(receipts["plan_sha256"] == plan_hash, "receipts use a different plan")
        # Preserve numeric field types elsewhere; only absolute decision
        # limits need the exact decimal value from the pinned bytes.
        plan["absolute"] = decode_json(plan_bytes, parse_float=Decimal)["absolute"]
        report = score(plan, receipts, args.receipts.resolve().parent)
    except INVALID_CAPTURE_ERRORS + (OverflowError, InvalidOperation) as error:
        parser.error(str(error))
    report["sources"] = {
        "plan": {
            "path": str(args.plan),
            "sha256": plan_hash,
            "independently_pinned": args.plan_sha256 is not None,
        },
        "receipts": {"path": str(args.receipts), "sha256": receipts_hash},
    }
    if "qualification" in report:
        report["qualification"]["sources"] = report["sources"]
    print(json.dumps(report, indent=2, allow_nan=False, default=float))
    return {"pass": 0, "fail": 1, "inconclusive": 3}[report["status"]]


if __name__ == "__main__":
    raise SystemExit(main())
