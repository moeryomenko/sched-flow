"""Describe stage timings from an independently checked native CPU replay."""

import argparse
import hashlib
import json
from pathlib import Path
from statistics import median

from cpu_workloads import classes, read_json, reconcile, validate_ledger


FLOW_INTERVALS = {
    "offer_to_submission": ("offer_ns", "submit_ns"),
    "submission_to_admission": ("submit_ns", "accept_ns"),
    "dependency_resolution": ("accept_ns", "ready_ns"),
    "execution_end_to_terminal": ("end_ns", "terminal_ns"),
    "terminal_to_retirement": ("terminal_ns", "release_ns"),
    "retirement_to_receiver_delivery": ("release_ns", "delivery_ns"),
    "receiver_delivery_to_completion": ("delivery_ns", "finish_ns"),
    "submission_to_completion": ("submit_ns", "finish_ns"),
}

SEGMENT_INTERVALS = {
    "eligibility_to_dispatch": ("eligible_ns", "dispatch_ns"),
    "dispatch_to_execution": ("dispatch_ns", "start_ns"),
    "execution": ("start_ns", "end_ns"),
}


def describe(rows, start, end, *, absent=0):
    values = [row[end] - row[start] for row in rows if start in row and end in row]
    result = {
        "unit": "ns",
        "samples": len(values),
        "missing": len(rows) - len(values) + absent,
    }
    if not values:
        return result | {"status": "unavailable", "reason": "no-observed-intervals"}
    return result | {
        "status": "partial" if result["missing"] else "available",
        "min": min(values),
        "median": median(values),
        "max": max(values),
    }


def stages(ledger, capture):
    proof = reconcile(ledger, capture)
    events = {event["id"]: event for event in capture["events"]}
    by_class = {}
    for kind in classes(ledger["workload"]):
        offers = [offer for offer in ledger["offers"] if offer["kind"] == kind]
        rows = [
            events[offer["id"]] | {"offer_ns": offer["offer_ns"]}
            for offer in offers
            if events[offer["id"]]["status"] == "completed"
        ]
        segments = [segment for row in rows for segment in row["segments"]]
        hops = ledger["hops"]
        rounds = min(8, hops)
        expected = (hops + rounds - 1) // rounds if kind == "ves" else 1
        complete = [row for row in rows if len(row["segments"]) == expected]
        by_class[kind] = {
            "offered": len(offers),
            "completed": len(rows),
            "flow_intervals": {
                name: (
                    describe(complete, start, end, absent=len(rows) - len(complete))
                    if name == "execution_end_to_terminal"
                    else describe(rows, start, end)
                )
                for name, (start, end) in FLOW_INTERVALS.items()
            },
            "segment_intervals": {
                name: describe(
                    segments, start, end, absent=len(rows) * expected - len(segments)
                )
                for name, (start, end) in SEGMENT_INTERVALS.items()
            },
            "queue_insertion": {
                "status": "unavailable",
                "reason": "no-queue-tracepoint",
            },
            "queue_removal": {"status": "unavailable", "reason": "no-queue-tracepoint"},
        }
    return {
        "schema_version": 1,
        "execution_mode": "diagnostic",
        "capture_gate_pass": proof["capture_gate_pass"],
        "lost_records": capture["lost_records"],
        "clock_source": "C++ steady_clock",
        "by_class": by_class,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ledger", type=Path)
    parser.add_argument("capture", type=Path)
    args = parser.parse_args()
    try:
        workload_bytes = args.ledger.read_bytes()
        ledger = read_json(workload_bytes)
        validate_ledger(ledger)
        capture_bytes = args.capture.read_bytes()
        capture = read_json(capture_bytes)
        workload_digest = hashlib.sha256(workload_bytes).hexdigest()
        if capture["trace_sha256"] != workload_digest:
            raise ValueError("capture belongs to a different ledger")
        evidence = stages(ledger, capture)
        evidence.update(
            workload_ledger_digest=workload_digest,
            capture_sha256=hashlib.sha256(capture_bytes).hexdigest(),
        )
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(str(error))
    print(json.dumps(evidence, allow_nan=False))


if __name__ == "__main__":
    main()
