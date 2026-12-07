"""Successor memory v1 input projection; not an executable native adapter.

Each rank identifies a physical-unit permutation and bounded timing offsets.
Allocate ranks uniquely across all unrelated blocks, cells and phases before
capture. Capacity is not proof of feasible geometry or observed populations.
The native reader validates permutation, timing, controls and trailing input.
This module does not authenticate capture or bind raw replay to the wire.
Legacy memory input retains its fixed-order checks.
"""

import json
import math


PERMUTATIONS = math.factorial(8)
CAPACITY = PERMUTATIONS * 8**16
_RAMP = (1, 2, 3, 4, 5, 6, 7, 8, -1, -2, 7, 8, -3, -4, -5, -6, -7, -8)
_RATES = {"nominal": 3_000_000, "near-knee": 1_500_000, "overload": 750_000}
_FIELDS = {"format", "load", "cutoff_ns", "no_observers", "rank", "offers"}


def rank_range(start, count):
    """Reserve a bounded half-open rank interval; callers must make it disjoint."""
    if (
        type(start) is not int
        or type(count) is not int
        or start < 0
        or count <= 0
        or start + count > CAPACITY
    ):
        raise ValueError("memory input capacity exceeded")
    return range(start, start + count)


def permutation(rank):
    """Map a permutation rank to one unique physical unit permutation."""
    if type(rank) is not int or not 0 <= rank < PERMUTATIONS:
        raise ValueError("memory permutation capacity exceeded")
    available, result = list(range(8)), []
    for remaining in range(7, -1, -1):
        index, rank = divmod(rank, math.factorial(remaining))
        result.append(available.pop(index))
    return tuple(result)


def make_input(load, cutoff_ns, no_observers, rank):
    """Create the exact committed successor input for one memory block."""
    if (
        load not in _RATES
        or type(cutoff_ns) is not int
        or not 0 < cutoff_ns <= 18 * _RATES[load]
        or type(no_observers) is not bool
    ):
        raise ValueError("invalid memory geometry or control")
    if type(rank) is not int or not 0 <= rank < CAPACITY:
        raise ValueError("memory input capacity exceeded")
    timing, unit_rank = divmod(rank, PERMUTATIONS)
    units = permutation(unit_rank)
    spacing = _RATES[load]
    quantum = spacing // 32
    if timing and cutoff_ns <= 17 * spacing + 7 * quantum:
        raise ValueError("cutoff does not cover the memory schedule")
    offers = []
    for i, action in enumerate(_RAMP):
        offset = 0
        if i >= 2:
            timing, digit = divmod(timing, 8)
            offset = digit * quantum
        offers.append(
            dict(
                id=i,
                offer_ns=i * spacing + offset,
                kind="demand" if action > 0 else "return",
                unit=units[abs(action) - 1],
            )
        )
    return dict(
        format="successor-memory-input-v1",
        load=load,
        cutoff_ns=cutoff_ns,
        no_observers=no_observers,
        rank=rank,
        offers=offers,
    )


def validate(trace, *, load, cutoff_ns, no_observers):
    """Check every input field against independently committed geometry."""
    try:
        if not isinstance(trace, dict) or set(trace) != _FIELDS:
            raise ValueError("invalid memory input fields")
        expected = make_input(load, cutoff_ns, no_observers, trace["rank"])
        # JSON encoding distinguishes booleans from integers in nested rows.
        if json.dumps(trace, sort_keys=True, allow_nan=False) != json.dumps(
            expected, sort_keys=True
        ):
            raise ValueError("memory input contradicts committed geometry")
    except (KeyError, TypeError) as error:
        raise ValueError("malformed memory input") from error


def _self_validate(trace):
    try:
        validate(
            trace,
            load=trace["load"],
            cutoff_ns=trace["cutoff_ns"],
            no_observers=trace["no_observers"],
        )
    except (KeyError, TypeError) as error:
        raise ValueError("malformed memory input") from error


def effective(trace):
    """Project executed controls and ordered offers, excluding rank labels."""
    _self_validate(trace)
    return {key: trace[key] for key in ("cutoff_ns", "no_observers", "offers")}


def wire(trace):
    """Serialize the v1 wire for the version-aware native reader."""
    _self_validate(trace)
    rows = [
        f"memory-successor-v1 {trace['cutoff_ns']} 0 0 "
        f"{int(trace['no_observers'])} {len(trace['offers'])}"
    ]
    rows.extend(
        f"{o['id']} {o['offer_ns']} {o['kind']} {o['unit']} 0 0"
        for o in trace["offers"]
    )
    return "\n".join(rows) + "\n"
