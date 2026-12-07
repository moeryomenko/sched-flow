#!/usr/bin/env python3
"""Summarize paired independent-run effects; see PAIRED.md."""
import argparse
import json
import math
import random
import re
import sys

METRICS = ("throughput_per_second", "p99_ns", "p999_ns")
COUNTS = ("offered", "completed", "rejected")


def _object(value, keys, label):
    if not isinstance(value, dict) or set(value) != set(keys):
        raise ValueError(f"{label}: expected keys {list(keys)}")


def _finite_tree(value):
    if isinstance(value, dict):
        return all(
            isinstance(k, str) and k and _finite_tree(v) for k, v in value.items()
        )
    if isinstance(value, list):
        return all(_finite_tree(v) for v in value)
    if isinstance(value, float):
        return math.isfinite(value)
    return value is None or isinstance(value, (str, int, bool))


def analyze(data, seed=0, resamples=10000):
    if (
        type(seed) is not int
        or type(resamples) is not int
        or not 2 <= resamples <= 100000
    ):
        raise ValueError(
            "seed must be an integer and resamples must be between 2 and 100000"
        )
    _object(data, ("schema_version", "pairs"), "document")
    if type(data["schema_version"]) is not int or data["schema_version"] != 1:
        raise ValueError("unsupported schema_version")
    pairs = data["pairs"]
    if not isinstance(pairs, list) or not pairs:
        raise ValueError("pairs must be a nonempty array")
    if len(pairs) > 10000 or len(pairs) * resamples > 10000000:
        raise ValueError("too many pairs or bootstrap draws")
    ids = set()
    reference = None
    outcomes = {arm: {k: 0 for k in COUNTS} for arm in ("system", "fixed")}
    samples = {arm: [] for arm in outcomes}
    differences = {metric: [] for metric in METRICS}
    for pair in pairs:
        _object(pair, ("pair_id", "system", "fixed"), "pair")
        pair_id = pair["pair_id"]
        if not isinstance(pair_id, str) or not pair_id.strip() or pair_id in ids:
            raise ValueError("pair_id must be a distinct nonempty string")
        ids.add(pair_id)
        for name in outcomes:
            arm = pair[name]
            _object(arm, ("configuration", "provenance", *COUNTS, *METRICS), name)
            config, provenance = arm["configuration"], arm["provenance"]
            if not isinstance(config, dict) or not config or not _finite_tree(config):
                raise ValueError("configuration must be a nonempty finite JSON object")
            _object(provenance, ("revision", "binary_sha256"), "provenance")
            for key, length in (("revision", 40), ("binary_sha256", 64)):
                if not isinstance(provenance[key], str) or not re.fullmatch(
                    r"[0-9a-f]{%d}" % length, provenance[key]
                ):
                    raise ValueError(f"invalid {key}")
            # Canonical serialization distinguishes booleans from integers.
            identity = json.dumps(
                [config, provenance],
                sort_keys=True,
                allow_nan=False,
                separators=(",", ":"),
            )
            if reference is None:
                reference = identity
            elif identity != reference:
                raise ValueError("mixed configuration or provenance")
            for key in COUNTS:
                if type(arm[key]) is not int or arm[key] < 0:
                    raise ValueError(f"{name}.{key} must be a nonnegative integer")
                outcomes[name][key] += arm[key]
            if (
                arm["offered"] != arm["completed"] + arm["rejected"]
                or arm["completed"] == 0
            ):
                raise ValueError(
                    "outcomes must account for all offers and include completions"
                )
            samples[name].append(arm["completed"])
            for key in METRICS:
                value = arm[key]
                try:
                    valid = (
                        type(value) in (int, float)
                        and math.isfinite(value)
                        and 0 <= value <= 1e100
                    )
                except OverflowError:
                    valid = False
                if not valid:
                    raise ValueError(f"{name}.{key} must be finite and nonnegative")
            if arm["p999_ns"] < arm["p99_ns"]:
                raise ValueError("p999_ns must be at least p99_ns")
        for key in METRICS:
            differences[key].append(pair["fixed"][key] - pair["system"][key])
    rng = random.Random(seed)
    effects = {}
    for key, values in differences.items():
        n = len(values)
        draws = sorted(
            math.fsum(rng.choice(values) for _ in range(n)) / n
            for _ in range(resamples)
        )
        effects[key] = {
            "mean_difference": math.fsum(values) / n,
            "ci95": [
                draws[int(0.025 * (resamples - 1))],
                draws[int(0.975 * (resamples - 1))],
            ],
        }
    return {
        "schema_version": 1,
        "pair_count": len(pairs),
        "minimum_pair_count_met": len(pairs) >= 15,
        "seed": seed,
        "resamples": resamples,
        "configuration": json.loads(reference)[0],
        "provenance": json.loads(reference)[1],
        "outcomes": outcomes,
        "pair_ids": [pair["pair_id"] for pair in pairs],
        "completed_samples_per_pair": samples,
        "effects": effects,
    }


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="normalized paired-run JSON")
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--resamples", type=int, default=10000)
    args = parser.parse_args()
    try:
        with open(args.input, encoding="utf-8") as source:
            data = json.load(source, object_pairs_hook=_unique_object)
        print(
            json.dumps(
                analyze(data, args.seed, args.resamples), indent=2, allow_nan=False
            )
        )
    except (OSError, ValueError, OverflowError) as error:
        print(f"paired: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
