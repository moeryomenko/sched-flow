"""Reconcile the scheduled offers with independently recorded run events."""

import argparse
import hashlib
import json
from pathlib import Path

SECOND_NS = 1_000_000_000


def describe(samples):
    """Return descriptive quantiles and suppress unsupported p99."""
    ordered = sorted(samples)
    count = len(ordered)
    result = {"n": count, "max": ordered[-1] if count else None}
    for percentile in (50, 95, 99):
        rank = (percentile * count + 99) // 100
        supported = count and (percentile != 99 or count >= 10_000)
        result[f"p{percentile}"] = ordered[rank - 1] if supported else None
    return result


def summarize(offers, events, cutoff):
    """Classify all offers as observed at the common cutoff."""
    by_id = {event["id"]: event for event in events}
    metrics = dict.fromkeys(
        (
            "submitted",
            "never_submitted",
            "rejected",
            "accepted",
            "expired",
            "completed",
            "on_time",
            "due",
            "accepted_due",
            "accepted_misses",
            "all_offer_deadline_failures",
            "unfinished",
        ),
        0,
    )
    samples = {
        key: []
        for key in (
            "producer_lag_ns",
            "reject_response_ns",
            "offer_to_finish_ns",
            "queue_ns",
            "service_ns",
            "unfinished_age_ns",
            "unsubmitted_age_ns",
        )
    }

    for offer in offers:
        scheduled = offer["offer_ns"]
        deadline = offer["deadline_ns"]
        event = by_id.get(offer["id"], {})
        submitted_at = event.get("submit_ns", cutoff)
        due = deadline <= cutoff
        finished_at = event.get("finish_ns", cutoff + 1)
        completed = finished_at <= cutoff
        on_time = completed and finished_at <= deadline
        metrics["due"] += due
        metrics["all_offer_deadline_failures"] += due and not on_time

        if submitted_at >= cutoff:
            metrics["never_submitted"] += 1
            samples["unsubmitted_age_ns"].append(cutoff - scheduled)
            continue
        metrics["submitted"] += 1
        samples["producer_lag_ns"].append(submitted_at - scheduled)

        if "reject_ns" in event:
            metrics["rejected"] += 1
            samples["reject_response_ns"].append(event["reject_ns"] - scheduled)
            continue

        metrics["accepted"] += 1
        metrics["accepted_due"] += due
        metrics["accepted_misses"] += due and not on_time
        if "start_ns" in event:
            samples["queue_ns"].append(event["start_ns"] - submitted_at)
        if completed:
            metrics["completed"] += 1
            metrics["on_time"] += on_time
            samples["offer_to_finish_ns"].append(finished_at - scheduled)
            samples["service_ns"].append(finished_at - event["start_ns"])
        elif "expire_ns" in event:
            metrics["expired"] += 1
        else:
            metrics["unfinished"] += 1
            samples["unfinished_age_ns"].append(cutoff - scheduled)

    metrics["offered"] = len(offers)
    for key in ("offered", "submitted", "completed", "on_time"):
        metrics[f"{key}_per_second"] = metrics[key] * SECOND_NS / cutoff
    for name, count, cohort in (
        ("rejection_fraction", "rejected", "offered"),
        ("unfinished_fraction", "unfinished", "offered"),
        ("accepted_miss_fraction", "accepted_misses", "accepted_due"),
        ("all_offer_deadline_failure_fraction", "all_offer_deadline_failures", "due"),
    ):
        metrics[name] = metrics[count] / metrics[cohort] if metrics[cohort] else None
    return metrics | {name: describe(values) for name, values in samples.items()}


def validate_events(offers, events, cutoff):
    """Reject duplicate IDs and impossible event ordering before evaluation."""
    by_id = {offer["id"]: offer for offer in offers}
    if len(offers) != len(by_id):
        raise ValueError("duplicate offer ID")
    seen = set()
    for event in events:
        job_id = event["id"]
        if job_id in seen or job_id not in by_id:
            raise ValueError(f"duplicate or unknown recorded ID: {job_id}")
        seen.add(job_id)
        offer = by_id[job_id]
        submit = event["submit_ns"]
        start = event.get("start_ns")
        finish = event.get("finish_ns")
        rejection = event.get("reject_ns")
        expiration = event.get("expire_ns")
        paths = sum(action is not None for action in (start, rejection, expiration))
        valid = offer["offer_ns"] <= submit < cutoff and paths <= 1
        valid &= rejection is None or rejection == submit
        valid &= (
            expiration is None
            or max(submit, offer["deadline_ns"]) <= expiration < cutoff
        )
        valid &= start is None or submit <= start < min(cutoff, offer["deadline_ns"])
        valid &= (start is None) == (finish is None)
        valid &= finish is None or (start is not None and start <= finish)
        if not valid:
            raise ValueError(f"invalid timestamps or outcomes for offer {job_id}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    trace_bytes = args.trace.read_bytes()
    run = json.loads(args.run.read_bytes())
    if run["trace_sha256"] != hashlib.sha256(trace_bytes).hexdigest():
        parser.error("run trace hash does not match input")

    trace = json.loads(trace_bytes)
    offers = trace["offers"]
    events = run["events"]
    cutoff = trace["window_ns"]
    validate_events(offers, events, cutoff)
    overall = summarize(offers, events, cutoff)
    # p99 is suppressed for comparative claims below the sample floor. For
    # capture quality, count lags above the gate directly using integer ranks.
    scheduled_by_id = {offer["id"]: offer["offer_ns"] for offer in offers}
    late_offers = sum(
        event["submit_ns"] - scheduled_by_id[event["id"]] > 250_000 for event in events
    )
    capture_ok = (
        run["lost_records"] == 0
        and overall["never_submitted"] == 0
        and late_offers * 100 <= overall["submitted"]
    )
    by_class = {}
    for kind in sorted({offer["kind"] for offer in offers}):
        class_offers = [offer for offer in offers if offer["kind"] == kind]
        class_ids = {offer["id"] for offer in class_offers}
        by_class[kind] = summarize(
            class_offers,
            [event for event in events if event["id"] in class_ids],
            cutoff,
        )
    resources = run["resources"]
    on_time = overall["on_time"]
    resources["cpu_seconds_per_on_time_completion"] = (
        resources["pre_serialization_cpu_ns"] / SECOND_NS / on_time if on_time else None
    )
    print(
        json.dumps(
            {
                "trace_sha256": run["trace_sha256"],
                "split": trace["split"],
                "repeat": trace["repeat"],
                "capture_gate_pass": capture_ok,
                "producer_lag_above_250us": late_offers,
                "lost_records": run["lost_records"],
                "overall": overall,
                "by_class": by_class,
                "resources": resources,
            },
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
