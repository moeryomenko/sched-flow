"""Shared statistics used by the producer diagnostic runners."""

import math
import statistics

RESAMPLES = 10_000
MINIMUM_PAIRS = 30


def nearest_rank_sorted(values, proportion):
    if not values:
        return None
    index = max(0, math.ceil(proportion * len(values)) - 1)
    return values[index]


def bootstrap_mean_interval(values, rng):
    if len(values) < MINIMUM_PAIRS:
        return None
    samples = sorted(
        statistics.mean(rng.choices(values, k=len(values))) for _ in range(RESAMPLES)
    )
    return [samples[249], samples[9749]]
