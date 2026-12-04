"""Generate and replay bounded development-only pressure workloads."""

import argparse
import hashlib
import json
from pathlib import Path
import random
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from evaluate import read_json
from scan_ledger import MAX_OFFERS, MAX_WINDOW_NS


MS = 1_000_000
PHASES = ("idle", "queued", "committed")
SEALS = (12 * MS, 21 * MS, 30 * MS)
WINDOWS = {"cancel": 180 * MS, "memory": 54 * MS, "shutdown": 72 * MS}
RATES = {
    "cancel": (20 * MS, 12 * MS, 9 * MS),
    "memory": (3 * MS, 1_500_000, 750_000),
    "shutdown": (3 * MS, 1_500_000, 750_000),
}
GEOMETRIES = ("nominal", "near-knee", "overload")


def generate(
    mode, seed, cutoff_ns, seal_ns, timeout_control, no_observers, geometry=None
):
    scaled = geometry is not None
    rate = RATES[mode][GEOMETRIES.index(geometry) if scaled else 0]
    window = (9 if mode == "cancel" else 18 if mode == "memory" else 24) * rate
    seals = tuple(rate * offers for offers in (4, 7, 10))
    if not (
        type(seed) is int
        and (0 <= seed < 2**32 if scaled else 2000 <= seed <= 2099)
        and type(cutoff_ns) is int
        and 0 < cutoff_ns <= window <= MAX_WINDOW_NS
        and seal_ns in (seals if mode == "shutdown" else (None,))
        and type(timeout_control) is bool
        and (not timeout_control or mode == "shutdown")
        and type(no_observers) is bool
        and (not no_observers or mode == "memory")
    ):
        raise ValueError("invalid development ledger bounds (seeds 2000–2099)")
    rng = random.Random(seed)
    if mode == "cancel":
        phases = list(PHASES) * 3
        rng.shuffle(phases)
        offers = []
        for frame, phase in enumerate(phases):
            start = frame * rate
            jitter = rng.randrange(0, MS)
            offers.extend(
                (
                    dict(
                        kind="target",
                        offer_ns=start + MS,
                        target_phase=phase,
                        stop_ns=start
                        + (jitter if phase == "idle" else 7 * MS + jitter),
                        pattern=rng.randrange(1, 256),
                    ),
                    dict(kind="background", offer_ns=start + 4 * MS),
                )
            )
    elif mode == "memory":
        # Demand exceeds the six-unit cap; then return and demand again.
        offers = [
            dict(
                kind="demand" if unit > 0 else "return",
                unit=abs(unit) - 1,
                offer_ns=index * rate,
            )
            for index, unit in enumerate(
                (1, 2, 3, 4, 5, 6, 7, 8, -1, -2, 7, 8, -3, -4, -5, -6, -7, -8)
            )
        ]
    else:
        offers = [dict(kind="work", offer_ns=index * rate) for index in range(24)]
    return dict(
        version=2 if scaled else 1,
        split="native-pressure-dev",
        repeat=0,
        mode=mode,
        seed=seed,
        window_ns=window,
        cutoff_ns=cutoff_ns,
        seal_ns=seal_ns,
        timeout_control=timeout_control,
        no_observers=no_observers,
        **({"geometry": geometry} if scaled else {}),
        offers=[dict(id=index, **offer) for index, offer in enumerate(offers)],
    )


def native_input(trace):
    keys = ("mode", "seed", "cutoff_ns", "seal_ns", "timeout_control", "no_observers")
    canonical = generate(*(trace[key] for key in keys), geometry=trace.get("geometry"))
    # Compare JSON encodings so booleans cannot replace integer fields.
    if len(canonical["offers"]) > MAX_OFFERS or json.dumps(
        trace, sort_keys=True
    ) != json.dumps(canonical, sort_keys=True):
        raise ValueError("invalid development ledger")
    header = (
        trace["mode"],
        trace["cutoff_ns"],
        trace["seal_ns"] or 0,
        int(trace["timeout_control"]),
        int(trace["no_observers"]),
        len(trace["offers"]),
    )
    rows = [" ".join(map(str, header))]
    for row in trace["offers"]:
        kind = row["kind"]
        argument = (
            PHASES.index(row["target_phase"])
            if kind == "target"
            else row.get("unit", 0)
        )
        rows.append(
            f"{row['id']} {row['offer_ns']} {kind} {argument} "
            f"{row.get('stop_ns', 0)} {row.get('pattern', 0)}"
        )
    return "\n".join(rows) + "\n"


def reconcile(trace, capture):
    cutoff = trace["cutoff_ns"]
    offers, events = trace["offers"], capture["events"]
    if len(offers) != len(events):
        raise ValueError("lost or extra authoritative disposition")
    ages = []
    counts = dict(
        offered=len(offers),
        submitted=0,
        unsubmitted=0,
        rejected=0,
        accepted=0,
        settled_by_cutoff=0,
        decisions_after_cutoff=0,
        arrived=0,
        queued_unsubmitted=0,
    )
    for offer, event in zip(offers, events, strict=True):
        if type(event["id"]) is not int or event["id"] != offer["id"]:
            raise ValueError("duplicate or misordered authoritative disposition")
        intended = offer["offer_ns"]
        arrival = event.get("arrival_ns")
        if arrival is not None:
            if type(arrival) is not int or not intended <= arrival < cutoff:
                raise ValueError("published arrival crossed a ledger boundary")
            counts["arrived"] += 1
        status = event["status"]
        if status == "unsubmitted":
            counts["unsubmitted"] += 1
            counts["queued_unsubmitted"] += arrival is not None
            if any(key in event for key in ("submit_ns", "decision_ns", "finish_ns")):
                raise ValueError("unsubmitted row claims a runtime attempt")
            continue
        submit, decision = event["submit_ns"], event["decision_ns"]
        if (
            type(submit) is not int
            or type(decision) is not int
            or not intended <= submit < cutoff
            or (arrival is not None and arrival > submit)
            or (trace["version"] == 2 and arrival is None)
            or decision < submit
        ):
            raise ValueError("offer submission/decision crossed a ledger boundary")
        counts["submitted"] += 1
        counts["decisions_after_cutoff"] += decision >= cutoff
        if status not in ("accepted", "rejected"):
            raise ValueError("unknown offer disposition")
        counts[status] += 1
        if status == "accepted":
            accepted = event.get("accept_ns")
            finish = event["finish_ns"]
            if (
                type(accepted) is not int
                or type(finish) is not int
                or not submit <= accepted <= min(finish, decision)
            ):
                raise ValueError("invalid accepted/finished chronology")
            if finish <= cutoff:
                counts["settled_by_cutoff"] += 1
            elif accepted <= cutoff:
                ages.append(cutoff - intended)
        elif (
            "finish_ns" in event
            or "accept_ns" in event
            or type(event.get("rejection_code")) is not int
        ):
            raise ValueError("rejection lacks its code or claims acceptance")
    runtime = capture.get("runtime_counts")
    if runtime is not None and runtime != {
        "offered": counts["submitted"],
        "accepted": counts["accepted"],
        "rejected": counts["rejected"],
        "delivered": counts["accepted"],
    }:
        raise ValueError(
            "runtime counters do not reconcile with per-offer dispositions"
        )
    counts.update(
        unfinished=len(ages), oldest_unfinished_age_ns=max(ages, default=None)
    )
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    fixture = commands.add_parser("generate")
    fixture.add_argument("mode", choices=WINDOWS)
    fixture.add_argument("--seed", type=int, default=2021)
    fixture.add_argument("--cutoff-ns", type=int)
    fixture.add_argument("--seal-ns", type=int)
    fixture.add_argument("--geometry", choices=GEOMETRIES)
    fixture.add_argument("--timeout-control", action="store_true")
    fixture.add_argument("--no-observers", action="store_true")
    replay = commands.add_parser("replay")
    replay.add_argument("trace", type=Path)
    replay.add_argument("binary", type=Path)
    replay.add_argument("--cpu", required=True, type=int)
    args = parser.parse_args()
    try:
        if args.command == "generate":
            seal = args.seal_ns
            rate = RATES[args.mode][
                GEOMETRIES.index(args.geometry) if args.geometry else 0
            ]
            if args.mode == "shutdown" and seal is None:
                seal = rate * 7
            window = (WINDOWS[args.mode] // RATES[args.mode][0]) * rate
            cutoff = window if args.cutoff_ns is None else args.cutoff_ns
            result = generate(
                args.mode,
                args.seed,
                cutoff,
                seal,
                args.timeout_control,
                args.no_observers,
                args.geometry,
            )
        else:
            trace_bytes = args.trace.read_bytes()
            trace = read_json(trace_bytes)
            capture = subprocess.run(
                [str(args.binary.resolve()), str(args.cpu)],
                input=native_input(trace),
                text=True,
                stdout=subprocess.PIPE,
                timeout=12,
                check=True,
            )
            result = read_json(capture.stdout)
            result["summary"] = reconcile(trace, result)
            result["trace_sha256"] = hashlib.sha256(trace_bytes).hexdigest()
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        parser.error(str(error))
    print(json.dumps(result, separators=(",", ":"), allow_nan=False))


if __name__ == "__main__":
    main()
