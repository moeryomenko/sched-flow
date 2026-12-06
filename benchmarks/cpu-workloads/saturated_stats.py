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
    "scenario", "block", "policy", "config_digest", "status",
    "queue_nonempty_fraction", "trace_loss", "errors", "seconds", "completed_units",
}
CLASSES = {"ts", "ves"}
RESAMPLES = 10_000


def number(value, lower, upper=math.inf):
    try:
        valid = type(value) in (int, float) and math.isfinite(value) and lower <= value <= upper
    except OverflowError:
        valid = False
    if not valid:
        raise ValueError(f"expected a finite number in [{lower}, {upper}]")
    return value


def validate(row):
    if type(row) is not dict or not REQUIRED <= row.keys() or row.keys() - REQUIRED - {"class_p99_ns"}:
        raise ValueError("unexpected trial schema")
    for key in ("scenario", "config_digest"):
        if type(row[key]) is not str or not row[key].strip():
            raise ValueError(f"invalid {key}")
    block = row["block"]
    if not (type(block) is int and block >= 0 or type(block) is str and block.strip()):
        raise ValueError("invalid block")
    if row["policy"] not in POLICIES or row["status"] != "valid":
        raise ValueError("invalid policy or trial status")
    for key in ("trace_loss", "errors"):
        if type(row[key]) is not int or row[key] != 0:
            raise ValueError(f"nonzero or invalid {key}")
    number(row["queue_nonempty_fraction"], .99, 1)
    number(row["seconds"], 30, 120)
    if number(row["completed_units"], 0) <= 0:
        raise ValueError("completed_units must be positive")
    if "class_p99_ns" in row:
        latency = row["class_p99_ns"]
        if type(latency) is not dict or not latency or not latency.keys() <= CLASSES:
            raise ValueError("invalid class p99 schema")
        if any(number(value, 0) <= 0 for value in latency.values()):
            raise ValueError("class p99 must be positive")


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
            effects[f"p99/{cls}/{contrast}"] = (
                math.log(arms[numerator]["class_p99_ns"][cls])
                - math.log(arms[denominator]["class_p99_ns"][cls])
            )
    return effects


def ratios(values):
    try:
        result = [math.exp(value) for value in values]
    except OverflowError as error:
        raise ValueError("ratio outside representable range") from error
    if any(value == 0 for value in result):
        raise ValueError("ratio outside representable range")
    return result


def analyze(rows, seed=42):
    groups = defaultdict(dict)
    for row in rows:
        validate(row)
        arms = groups[row["scenario"], row["block"]]
        if row["policy"] in arms:
            raise ValueError("duplicate arm")
        arms[row["policy"]] = row
    if not groups:
        raise ValueError("empty evidence")

    scenarios = defaultdict(list)
    for scenario, block in sorted(groups, key=lambda key: (key[0], type(key[1]).__name__, key[1])):
        scenarios[scenario].append(block_effects(groups[scenario, block]))
    family_size = 0
    for blocks in scenarios.values():
        if len(blocks) < 20:
            raise ValueError("need at least 20 independent complete blocks")
        if any(block.keys() != blocks[0].keys() for block in blocks):
            raise ValueError("latency population mismatch across blocks")
        family_size += len(blocks[0])

    # Bonferroni percentile intervals over the declared family. Use the
    # same block draw for every metric within a scenario.
    adjusted_tail = math.floor(RESAMPLES * .025 / family_size)
    if adjusted_tail < 1:
        raise ValueError("too many contrasts for the bootstrap tail resolution")
    rng = random.Random(seed)
    contrasts = {}
    for scenario, blocks in scenarios.items():
        n = len(blocks)
        metrics = blocks[0].keys()
        draws = {metric: [] for metric in metrics}
        for _ in range(RESAMPLES):
            sample = rng.choices(blocks, k=n)
            for metric in metrics:
                draws[metric].append(fmean(block[metric] for block in sample))
        contrasts[scenario] = {}
        for metric, estimates in draws.items():
            estimates.sort()
            point, low, high, adjusted_low, adjusted_high = ratios([
                fmean(block[metric] for block in blocks),
                estimates[250], estimates[9749],
                estimates[adjusted_tail - 1], estimates[-adjusted_tail],
            ])
            contrasts[scenario][metric] = {
                "ratio": point, "pointwise_ci95": [low, high],
                "bonferroni_ci95": [adjusted_low, adjusted_high], "blocks": n,
            }
    return {
        "scope": "development-only", "release_score": None, "mode": "exploratory",
        "bootstrap_resamples": RESAMPLES, "family_size": family_size, "contrasts": contrasts,
    }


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
            yield json.loads(line, object_pairs_hook=unique_object, parse_constant=reject_constant)
        except ValueError as error:
            raise ValueError(f"line {line_number}: {error}") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl")
    args = parser.parse_args()
    try:
        with open(args.jsonl, encoding="utf-8") as stream:
            result = analyze(read_rows(stream))
    except (OSError, ValueError) as error:
        print(json.dumps({
            "scope": "development-only", "release_score": None,
            "mode": "exploratory", "error": str(error),
        }))
        return 2
    print(json.dumps(result, indent=2, allow_nan=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
