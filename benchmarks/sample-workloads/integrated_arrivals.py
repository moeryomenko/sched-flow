"""Shape existing native ledgers while preserving their work and deadlines."""

from copy import deepcopy
from statistics import median

PROFILES = (
    "steady",
    "burst",
    "ramp-up",
    "ramp-down",
    "periodic",
    "phase-transition",
    "overload",
)


def arrival_offsets(profile, count, spacing):
    if profile not in PROFILES or type(count) is not int or count < 1:
        raise ValueError("unrecognized arrival profile or count")
    if type(spacing) is not int or spacing < 1:
        raise ValueError("arrival spacing must be positive")
    if profile == "steady":
        return [i * spacing for i in range(count)]
    if profile == "overload":
        return [i * spacing // 8 for i in range(count)]
    if profile == "burst":
        return [(i // 8) * 8 * spacing for i in range(count)]
    if profile == "periodic":
        return [(i // 8) * 8 * spacing + (i % 8) * spacing // 4 for i in range(count)]
    if profile == "phase-transition":
        middle = count // 2
        return [
            (3 * i if i <= middle else 3 * middle + i - middle) * spacing // 2
            for i in range(count)
        ]
    if profile == "ramp-up":
        return [i * (2 * count - i) * spacing // count for i in range(count)]
    return [i * i * spacing // count for i in range(count)]


def reshape(ledger, profile, spacing):
    result = deepcopy(ledger)
    offsets = arrival_offsets(profile, len(result["offers"]), spacing)
    for offer, arrival in zip(result["offers"], offsets):
        allowance = offer["deadline_ns"] - offer["offer_ns"]
        if allowance <= 0 or arrival >= result["window_ns"]:
            raise ValueError("shaped arrival or deadline is outside ledger geometry")
        offer.update(offer_ns=arrival, deadline_ns=arrival + allowance)
    return result


def accounting(ledger, events, *, completion_key, attempt_key, default_class):
    """Report all scheduled offers, even ones the replay could not submit."""
    by_id = {event["id"]: event for event in events}
    if len(by_id) != len(events) or by_id.keys() != {
        offer["id"] for offer in ledger["offers"]
    }:
        raise ValueError("missing or duplicate integrated offer receipt")
    classes = {}
    cutoff = ledger["window_ns"]
    for offer in ledger["offers"]:
        event = by_id[offer["id"]]
        kind = offer.get("kind", default_class)
        if event.get("kind", kind) != kind:
            raise ValueError("integrated offer class does not match ledger")
        row = classes.setdefault(
            kind,
            {
                "offered": 0,
                "attempted": 0,
                "completed_by_cutoff": 0,
                "completed_after_cutoff": 0,
                "deadline_met": 0,
                "latencies": [],
            },
        )
        row["offered"] += 1
        attempted = event.get(attempt_key)
        delivered = event.get(completion_key)
        if attempted is not None:
            if (
                type(attempted) is not int
                or not offer["offer_ns"] <= attempted < cutoff
            ):
                raise ValueError("integrated offer attempt violates scheduled arrival")
            row["attempted"] += 1
        if delivered is not None:
            if attempted is None or type(delivered) is not int or delivered < attempted:
                raise ValueError("integrated completion has no valid attempt")
            if delivered < cutoff:
                row["completed_by_cutoff"] += 1
                row["deadline_met"] += delivered <= offer["deadline_ns"]
                row["latencies"].append(delivered - offer["offer_ns"])
            else:
                row["completed_after_cutoff"] += 1
    for row in classes.values():
        samples = row.pop("latencies")
        row["deadline_missed"] = row["offered"] - row["deadline_met"]
        row["unattempted"] = row["offered"] - row["attempted"]
        row["arrival_to_completion_ns"] = (
            {
                "status": "available",
                "samples": len(samples),
                "median": median(samples),
                "max": max(samples),
            }
            if samples
            else {
                "status": "unavailable",
                "reason": "no-completions-before-cutoff",
                "samples": 0,
            }
        )
    return classes
