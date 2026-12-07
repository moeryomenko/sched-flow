#!/usr/bin/env python3
"""Development-only paired analysis of independently audited SMT trials."""

import argparse
from collections import defaultdict
import json
import math
import random
from statistics import fmean

POLICIES = ("fixed1", "fixed2", "adaptive")
CONTRASTS = (("adaptive", "fixed1"), ("adaptive", "fixed2"), ("fixed2", "fixed1"))
REQUIRED = {
    "scenario",
    "block",
    "policy",
    "config_digest",
    "status",
    "queue_nonempty_fraction",
    "trace_loss",
    "errors",
    "seconds",
    "completed_units",
}
CLASSES = {"ts", "ves"}
RESAMPLES = 10_000
DISPOSITIONS = {
    "on_time",
    "publication_rejected",
    "backlog_rejected",
    "admission_timeout",
    "cutoff",
    "retirement_timeout",
}
FINITENESS = (
    "both_finite",
    "candidate_only_finite",
    "reference_only_finite",
    "neither_finite",
)
DEADLINE_NS = 10_000_000


def number(value, lower, upper=math.inf):
    try:
        valid = (
            type(value) in (int, float)
            and math.isfinite(value)
            and lower <= value <= upper
        )
    except OverflowError:
        valid = False
    if not valid:
        raise ValueError(f"expected a finite number in [{lower}, {upper}]")
    return value


def validate(row):
    if (
        type(row) is not dict
        or not REQUIRED <= row.keys()
        or row.keys() - REQUIRED - {"class_p99_ns"}
    ):
        raise ValueError("unexpected trial schema")
    validate_identity(row)
    if row["policy"] not in POLICIES or row["status"] != "valid":
        raise ValueError("invalid policy or trial status")
    for key in ("trace_loss", "errors"):
        if type(row[key]) is not int or row[key] != 0:
            raise ValueError(f"nonzero or invalid {key}")
    number(row["queue_nonempty_fraction"], 0.99, 1)
    number(row["seconds"], 30, 120)
    if number(row["completed_units"], 0) <= 0:
        raise ValueError("completed_units must be positive")
    if "class_p99_ns" in row:
        latency = row["class_p99_ns"]
        if type(latency) is not dict or not latency or not latency.keys() <= CLASSES:
            raise ValueError("invalid class p99 schema")
        if any(number(value, 0) <= 0 for value in latency.values()):
            raise ValueError("class p99 must be positive")


def validate_identity(row):
    for key in ("scenario", "config_digest"):
        if type(row[key]) is not str or not row[key].strip():
            raise ValueError(f"invalid {key}")
    block = row["block"]
    if not (type(block) is int and block >= 0 or type(block) is str and block.strip()):
        raise ValueError("invalid block")


def checked_count(value, low=0, high=1_000_000):
    if type(value) is not int or not low <= value <= high:
        raise ValueError(f"expected integer count in [{low}, {high}]")
    return value


def validate_deadline_config(config):
    if type(config) is not dict or set(config) != {
        "adaptive_absolute_budget_percent",
        "adaptive_vs_fixed1_margin_pp",
    }:
        raise ValueError("invalid deadline configuration schema")
    return {
        "deadline_miss_percent/adaptive": number(
            config["adaptive_absolute_budget_percent"], 0, 100
        ),
        "deadline_miss_pp/adaptive-fixed1": number(
            config["adaptive_vs_fixed1_margin_pp"], 0, 100
        ),
    }


def offer_counts(raw, expected):
    if type(raw) is not dict or not raw.keys() <= DISPOSITIONS:
        raise ValueError("invalid offer dispositions")
    if sum(checked_count(count) for count in raw.values()) != expected:
        raise ValueError("dispositions do not conserve scheduled offers")
    return raw


def validate_open_loop(row):
    if set(row) != {"scenario", "block", "config_digest", "schedule", "audit"}:
        raise ValueError("unexpected audited open-loop row schema")
    validate_identity(row)
    audit = row["audit"]
    if (
        type(audit) is not dict
        or audit.get("scope") != "development-only"
        or "release_score" not in audit
        or audit["release_score"] is not None
        or audit.get("status") != "unqualified"
        or audit.get("mode") != "open-loop"
        or audit.get("provenance_pins_matched") is not True
        or audit.get("policy") not in POLICIES
    ):
        raise ValueError("expected open-loop audit with matched provenance pins")
    schedule = row["schedule"]
    if type(schedule) is not dict or set(schedule) != {
        "offered_per_core_per_second",
        "warmup_seconds",
        "ves_percent",
    }:
        raise ValueError("invalid open-loop schedule schema")
    rate = checked_count(schedule["offered_per_core_per_second"], 1, 100_000)
    warmup = checked_count(schedule["warmup_seconds"], 0, 10)
    percent = checked_count(schedule["ves_percent"], 0, 100)
    if percent not in (0, 25, 50, 75, 100):
        raise ValueError("unsupported class ratio")
    seconds = number(audit.get("seconds"), 30, 120)
    duration_ns = round(seconds * 1_000_000_000)
    if duration_ns / 1_000_000_000 != seconds:
        raise ValueError("duration must be in whole nanoseconds")
    warmup_total = warmup * rate
    measurement_total, remainder = divmod(duration_ns * rate, 1_000_000_000)
    total = checked_count(warmup_total + measurement_total, 1)
    if remainder:
        raise ValueError("open-loop schedule has partial offer")
    warmup_ves = warmup_total * percent // 100
    measurement_ves = total * percent // 100 - warmup_ves
    expected_warmup = {"ts": warmup_total - warmup_ves, "ves": warmup_ves}
    expected = {"ts": measurement_total - measurement_ves, "ves": measurement_ves}
    active = {cls for cls, count in expected.items() if count > 0}
    cores = audit.get("cores")
    if type(cores) is not list or len(cores) not in (1, 2, 4, 7, 8):
        raise ValueError("invalid audited core population")
    summaries = {}
    seen_cpus = set()
    for core in cores:
        if (
            type(core) is not dict
            or checked_count(core.get("scheduled_offers")) != total
        ):
            raise ValueError("invalid scheduled offer count")
        primary = checked_count(core.get("primary"))
        peer = checked_count(core.get("peer"))
        if primary == peer or seen_cpus.intersection((primary, peer)):
            raise ValueError("duplicate logical CPU")
        seen_cpus.update((primary, peer))
        classes = core.get("classes")
        if type(classes) is not dict or set(classes) != active:
            raise ValueError("invalid open-loop class population")
        summaries[primary, peer] = {}
        drops = {"rejected": 0, "overload": 0, "missed": 0}
        for cls, record in classes.items():
            if type(record) is not dict:
                raise ValueError("invalid audited class")
            warm = offer_counts(record.get("warmup_offers"), expected_warmup[cls])
            measured = offer_counts(record.get("measurement_offers"), expected[cls])
            for outcomes in (warm, measured):
                drops["rejected"] += outcomes.get("publication_rejected", 0)
                drops["overload"] += outcomes.get("backlog_rejected", 0)
                drops["missed"] += outcomes.get("cutoff", 0) + outcomes.get(
                    "admission_timeout", 0
                )
            rank = (99 * expected[cls] + 99) // 100
            finite = rank <= measured.get("on_time", 0)
            if (
                "all_offer_p99_ns" not in record
                or record.get("all_offer_p99_finite") is not finite
            ):
                raise ValueError(
                    "all-offer p99 finiteness disagrees with audited counts"
                )
            latency = record["all_offer_p99_ns"]
            if finite:
                checked_count(latency, 1, DEADLINE_NS)
            elif latency is not None:
                raise ValueError("expected null for nonfinite all-offer p99")
            summaries[primary, peer][cls] = (expected[cls], measured, latency)
        if any(checked_count(core.get(key)) != value for key, value in drops.items()):
            raise ValueError("offer dispositions disagree with audited counters")
    return {
        "policy": audit["policy"],
        "config_digest": row["config_digest"],
        "schedule": schedule,
        "seconds": seconds,
        "cores": summaries,
    }


def open_loop_effects(arms):
    first = arms["fixed1"]
    if any(
        (arm["schedule"], arm["seconds"], arm["cores"].keys())
        != (first["schedule"], first["seconds"], first["cores"].keys())
        for arm in arms.values()
    ):
        raise ValueError("open-loop arms have unmatched schedules or topology")
    effects, finiteness = {}, {}
    classes = sorted(next(iter(first["cores"].values())))
    for cls in classes:
        n = sum(population[cls][0] for population in first["cores"].values())
        misses = {
            policy: n
            - sum(
                population[cls][1].get("on_time", 0)
                for population in arm["cores"].values()
            )
            for policy, arm in arms.items()
        }
        effects[f"deadline_miss_percent/adaptive/{cls}"] = 100 * misses["adaptive"] / n
        effects[f"deadline_miss_pp/adaptive-fixed1/{cls}"] = (
            100 * (misses["adaptive"] - misses["fixed1"]) / n
        )
        for primary, peer in sorted(first["cores"]):
            for candidate, reference in CONTRASTS:
                metric = f"all_offer_p99/{cls}/{primary}-{peer}/{candidate}/{reference}"
                numerator = arms[candidate]["cores"][primary, peer][cls][2]
                denominator = arms[reference]["cores"][primary, peer][cls][2]
                finiteness[metric] = FINITENESS[
                    2 * (numerator is None) + (denominator is None)
                ]
                if denominator is None:
                    effects[metric] = None
                elif numerator is None:
                    effects[metric] = math.inf
                else:
                    effects[metric] = math.log(numerator / denominator)
    return effects, finiteness


def block_effects(arms):
    if set(arms) != set(POLICIES):
        raise ValueError("incomplete block")
    if len({arm["config_digest"] for arm in arms.values()}) != 1:
        raise ValueError("configuration mismatch")
    classes = set(arms["fixed1"].get("class_p99_ns", {}))
    if any(set(arm.get("class_p99_ns", {})) != classes for arm in arms.values()):
        raise ValueError("latency population mismatch")
    rates = {
        policy: math.log(arm["completed_units"]) - math.log(arm["seconds"])
        for policy, arm in arms.items()
    }
    effects = {}
    for numerator, denominator in CONTRASTS:
        contrast = f"{numerator}/{denominator}"
        effects[f"throughput/{contrast}"] = rates[numerator] - rates[denominator]
        for cls in sorted(classes):
            effects[f"p99/{cls}/{contrast}"] = math.log(
                arms[numerator]["class_p99_ns"][cls]
            ) - math.log(arms[denominator]["class_p99_ns"][cls])
    return effects


def ratios(values):
    try:
        result = [math.exp(value) for value in values]
    except OverflowError as error:
        raise ValueError("ratio outside representable range") from error
    if any(value == 0 for value in result):
        raise ValueError("ratio outside representable range")
    return result


def extended_ratios(values):
    return ["infinity" if value == math.inf else ratios([value])[0] for value in values]


def upper_verdict(interval, threshold):
    low, high = (math.inf if value == "infinity" else value for value in interval)
    if high <= threshold:
        return "PASS"
    return "FAIL" if low > threshold else "INCONCLUSIVE"


def analyze(rows, seed=42, deadline_config=None):
    budgets = (
        validate_deadline_config(deadline_config)
        if deadline_config is not None
        else None
    )
    groups = defaultdict(dict)
    open_scenarios, saturation_scenarios = set(), set()
    evidence = defaultdict(list)
    for row in rows:
        audited = budgets is not None and type(row) is dict and "audit" in row
        if audited:
            arm = validate_open_loop(row)
            open_scenarios.add(row["scenario"])
        else:
            validate(row)
            arm = row
            saturation_scenarios.add(row["scenario"])
        arms = groups[row["scenario"], row["block"]]
        if arm["policy"] in arms:
            raise ValueError("duplicate arm")
        arms[arm["policy"]] = arm
    if not groups:
        raise ValueError("empty evidence")
    if open_scenarios & saturation_scenarios:
        raise ValueError("open-loop and saturation rows require distinct scenarios")
    if budgets is not None and not open_scenarios:
        raise ValueError("deadline comparison requires audited open-loop evidence")

    scenarios = defaultdict(list)
    open_schedules = {}
    per_scenario_finiteness = defaultdict(
        lambda: defaultdict(lambda: dict.fromkeys(FINITENESS, 0))
    )
    for scenario, block in sorted(
        groups, key=lambda key: (key[0], type(key[1]).__name__, key[1])
    ):
        arms = groups[scenario, block]
        if scenario in open_scenarios:
            if set(arms) != set(POLICIES):
                raise ValueError("incomplete block")
            if len({arm["config_digest"] for arm in arms.values()}) != 1:
                raise ValueError("configuration mismatch")
            first = arms["fixed1"]
            schedule_key = (first["schedule"], first["seconds"], first["cores"].keys())
            if open_schedules.setdefault(scenario, schedule_key) != schedule_key:
                raise ValueError("open-loop schedule or topology changed across blocks")
            effects, finiteness = open_loop_effects(arms)
            for metric, category in finiteness.items():
                per_scenario_finiteness[scenario][metric][category] += 1
            evidence[scenario].append(
                {
                    "block": block,
                    "config_digest": arms["fixed1"]["config_digest"],
                    "schedule": arms["fixed1"]["schedule"],
                    "seconds": arms["fixed1"]["seconds"],
                    "arms": {
                        policy: {
                            f"{primary}-{peer}": {
                                cls: {"scheduled": count, "dispositions": dispositions}
                                for cls, (count, dispositions, _) in sorted(
                                    population.items()
                                )
                            }
                            for (primary, peer), population in sorted(
                                arms[policy]["cores"].items()
                            )
                        }
                        for policy in POLICIES
                    },
                }
            )
        else:
            effects = block_effects(arms)
        scenarios[scenario].append(effects)
    family_size = 0
    for blocks in scenarios.values():
        if len(blocks) < 20:
            raise ValueError("need at least 20 independent complete blocks")
        if any(block.keys() != blocks[0].keys() for block in blocks):
            raise ValueError("latency population mismatch across blocks")
        family_size += len(blocks[0])

    # Bonferroni percentile intervals over the declared family. Use the
    # same block draw for every metric within a scenario.
    adjusted_tail = math.floor(RESAMPLES * 0.025 / family_size)
    if adjusted_tail < 1:
        raise ValueError("too many contrasts for the bootstrap tail resolution")
    rng = random.Random(seed)
    contrasts = {}
    for scenario, blocks in scenarios.items():
        n = len(blocks)
        metrics = blocks[0].keys()
        estimable = [
            metric
            for metric in metrics
            if all(block[metric] is not None for block in blocks)
        ]
        draws = {metric: [] for metric in estimable}
        for _ in range(RESAMPLES):
            sample = rng.choices(blocks, k=n)
            for metric in estimable:
                draws[metric].append(fmean(block[metric] for block in sample))
        contrasts[scenario] = {}
        for metric in metrics:
            interval = {}
            contrasts[scenario][metric] = interval
            all_offer = metric.startswith("all_offer_p99/")
            deadline = metric.startswith("deadline_miss_")
            if all_offer:
                interval["paired_finiteness"] = per_scenario_finiteness[scenario][
                    metric
                ]
            if metric not in draws:
                interval.update(
                    ratio=None,
                    pointwise_ci95=None,
                    bonferroni_ci95=None,
                    blocks=n,
                    verdict="INCONCLUSIVE",
                    reason="nonfinite reference p99",
                )
                continue
            estimates = sorted(draws[metric])
            values = [
                fmean(block[metric] for block in blocks),
                estimates[250],
                estimates[9749],
                estimates[adjusted_tail - 1],
                estimates[-adjusted_tail],
            ]
            if not deadline:
                values = extended_ratios(values) if all_offer else ratios(values)
            point, low, high, adjusted_low, adjusted_high = values
            interval.update(
                {
                    "estimate" if deadline else "ratio": point,
                    "pointwise_ci95": [low, high],
                    "bonferroni_ci95": [adjusted_low, adjusted_high],
                    "blocks": n,
                }
            )
            if deadline or all_offer and metric.endswith("/adaptive/fixed1"):
                threshold = budgets[metric.rsplit("/", 1)[0]] if deadline else 1.10
                interval.update(
                    upper_threshold=threshold,
                    verdict=upper_verdict(interval["bonferroni_ci95"], threshold),
                )
    result = {
        "scope": "development-only",
        "release_score": None,
        "mode": "exploratory",
        "bootstrap_resamples": RESAMPLES,
        "family_size": family_size,
        "contrasts": contrasts,
    }
    if budgets is not None:
        result.update(
            deadline_config=deadline_config, open_loop_evidence=dict(evidence)
        )
    return result


def unique_object(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError(f"duplicate JSON key {key}")
        obj[key] = value
    return obj


def reject_constant(value):
    raise ValueError(f"invalid JSON number {value}")


def read_rows(stream):
    for line_number, line in enumerate(stream, 1):
        try:
            yield json.loads(
                line, object_pairs_hook=unique_object, parse_constant=reject_constant
            )
        except ValueError as error:
            raise ValueError(f"line {line_number}: {error}") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl")
    parser.add_argument(
        "--deadline-config", help="enable prospective open-loop endpoints"
    )
    args = parser.parse_args()
    try:
        deadline_config = None
        if args.deadline_config:
            with open(args.deadline_config, encoding="utf-8") as stream:
                deadline_config = json.load(
                    stream,
                    object_pairs_hook=unique_object,
                    parse_constant=reject_constant,
                )
            validate_deadline_config(deadline_config)
        with open(args.jsonl, encoding="utf-8") as stream:
            result = analyze(read_rows(stream), deadline_config=deadline_config)
    except (OSError, ValueError) as error:
        print(
            json.dumps(
                {
                    "scope": "development-only",
                    "release_score": None,
                    "mode": "exploratory",
                    "error": str(error),
                }
            )
        )
        return 2
    print(json.dumps(result, indent=2, allow_nan=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
