"""Committed successor shutdown schedules and their proposed native wire form.

The first two offers still encode the nominal spacing. The scheduled seal
and the offer on its boundary stay fixed. Other offers vary within their
spacing slots. Actual shutdown phases require native replay and audit.
The version-aware native reader checks this wire; independent replay
and actual shutdown phase observations remain required.
"""

import json


FORMAT = "successor-shutdown-input-v1"
_RATES = {"nominal": 3_000_000, "near-knee": 1_500_000, "overload": 750_000}
_SEAL_COORDINATES = (4, 7, 10)
_OFFER_COUNT = 24
_OFFSET_VARIANTS = 8
RANK_CAPACITY = _OFFSET_VARIANTS ** (_OFFER_COUNT - 3)
_FIELDS = {
    "format",
    "load",
    "cutoff_ns",
    "seal_ns",
    "timeout_control",
    "seal_coordinate",
    "rank",
    "offers",
}


def make_input(load, cutoff_ns, seal_coordinate, timeout_control, rank):
    """Create the exact scheduled inputs for one committed shutdown block."""
    if (
        not isinstance(load, str)
        or load not in _RATES
        or type(seal_coordinate) is not int
        or seal_coordinate not in _SEAL_COORDINATES
        or type(timeout_control) is not bool
        or type(rank) is not int
        or not 0 <= rank < RANK_CAPACITY
        or type(cutoff_ns) is not int
    ):
        raise ValueError("invalid shutdown geometry or control")
    spacing = _RATES[load]
    quantum = spacing // 32
    # Every rank must supply the same number of in-window scheduled offers.
    if (
        not (_OFFER_COUNT - 1) * spacing + (_OFFSET_VARIANTS - 1) * quantum
        < cutoff_ns
        <= _OFFER_COUNT * spacing
    ):
        raise ValueError("cutoff does not cover the shutdown schedule")
    remainder = rank
    offers = []
    for index in range(_OFFER_COUNT):
        offset = 0
        if index not in (0, 1, seal_coordinate):
            remainder, digit = divmod(remainder, _OFFSET_VARIANTS)
            offset = digit * quantum
        offers.append(
            {"id": index, "kind": "work", "offer_ns": index * spacing + offset}
        )
    return {
        "format": FORMAT,
        "load": load,
        "cutoff_ns": cutoff_ns,
        "seal_ns": seal_coordinate * spacing,
        "timeout_control": timeout_control,
        "seal_coordinate": seal_coordinate,
        "rank": rank,
        "offers": offers,
    }


def validate(trace, *, load, cutoff_ns, seal_coordinate, timeout_control):
    """Verify all bytes represented by the record against committed controls."""
    if not isinstance(trace, dict) or set(trace) != _FIELDS:
        raise ValueError("invalid shutdown input fields")
    expected = make_input(
        load, cutoff_ns, seal_coordinate, timeout_control, trace["rank"]
    )
    try:
        same = json.dumps(trace, sort_keys=True, allow_nan=False) == json.dumps(
            expected, sort_keys=True
        )
    except (ValueError, TypeError) as error:
        raise ValueError("malformed shutdown input") from error
    if not same:
        raise ValueError("shutdown input differs from committed geometry")


def _validate_embedded(trace):
    try:
        validate(
            trace,
            load=trace["load"],
            cutoff_ns=trace["cutoff_ns"],
            seal_coordinate=trace["seal_coordinate"],
            timeout_control=trace["timeout_control"],
        )
    except (KeyError, TypeError) as error:
        raise ValueError("malformed shutdown input") from error


def effective(trace):
    """Return replay-effective controls and ordered offers for a validated block."""
    _validate_embedded(trace)
    return {
        key: trace[key] for key in ("cutoff_ns", "seal_ns", "timeout_control", "offers")
    }


def wire(trace):
    """Serialize a validated input for a successor-native reader."""
    _validate_embedded(trace)
    rows = [
        f"shutdown-successor-v1 {trace['cutoff_ns']} {trace['seal_ns']} "
        f"{int(trace['timeout_control'])} 0 {len(trace['offers'])}"
    ]
    rows.extend(
        f"{offer['id']} {offer['offer_ns']} work 0 0 0" for offer in trace["offers"]
    )
    return "\n".join(rows) + "\n"
