"""Reconcile the scheduled offers with independently recorded run events."""

import argparse
import hashlib
import json
import math
from pathlib import Path

from scan_ledger import NATIVE_SCAN_SPLIT, validate_ledger

SECOND_NS = 1_000_000_000
NATIVE_SIGNED_MAX = (1 << 63) - 1
SCAN_TRACE_CAPACITY = 32
# Order on each producer's ring. None represents an emitted transition
# that the native runner drains but does not serialize.
SCAN_TRACE_RECORDS = {
    "submission": {
        "completed": (None, "accept_ns", None),  # offered, accepted, dependency_ready
        "rejected": (None, "reject_ns"),  # offered, rejected
    },
    "cpu": {
        "completed": (None, None, "start_ns", "end_ns")
    },  # eligible, dispatch, start, end
    "io": {"completed": (None, None, "delivery_ns")},  # terminal, release, delivery
}
SCAN_LIFECYCLE = tuple(
    field
    for records in SCAN_TRACE_RECORDS.values()
    for field in records["completed"]
    if field is not None
)
# Numeric flow_error values serialized by scan.cpp.
CONTENDED = 1
FRONTIER_EXHAUSTED = 10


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


def summarize(offers, events, cutoff, *, authoritative=False):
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
    if authoritative:
        metrics.update(accepted_after_cutoff=0, cutoff_admission_unknown=0)
        samples["acceptance_ns"] = []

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

        if "reject_ns" in event or event.get("status") == "rejected":
            metrics["rejected"] += 1
            if "reject_ns" in event:
                samples["reject_response_ns"].append(event["reject_ns"] - scheduled)
            continue

        metrics["accepted"] += 1
        metrics["accepted_due"] += due
        metrics["accepted_misses"] += due and not on_time
        accepted_at = event.get("accept_ns") if authoritative else submitted_at
        start = event.get("start_ns", cutoff)
        if accepted_at is not None and start < cutoff:
            samples["queue_ns"].append(start - accepted_at)
        if authoritative and accepted_at is not None:
            samples["acceptance_ns"].append(accepted_at - submitted_at)
        if completed:
            metrics["completed"] += 1
            metrics["on_time"] += on_time
            samples["offer_to_finish_ns"].append(finished_at - scheduled)
            end = event.get("end_ns") if authoritative else finished_at
            if "start_ns" in event and end is not None:
                samples["service_ns"].append(end - start)
        elif "expire_ns" in event:
            metrics["expired"] += 1
        elif authoritative and accepted_at is not None and accepted_at > cutoff:
            metrics["accepted_after_cutoff"] += 1
        elif (
            authoritative
            and accepted_at is None
            and min(
                event.get(key, cutoff + 1)
                for key in (
                    "decision_ns",
                    "start_ns",
                    "end_ns",
                    "delivery_ns",
                    "finish_ns",
                )
            )
            > cutoff
        ):
            metrics["cutoff_admission_unknown"] += 1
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


def read_json(data, *, strict_numbers=False):
    """Reject duplicate members and, when requested, non-finite numbers."""

    def unique_object(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError(f"duplicate JSON member: {key}")
            result[key] = value
        return result

    def reject_constant(value):
        raise ValueError(f"non-finite JSON number: {value}")

    def finite_float(value):
        result = float(value)
        if not math.isfinite(result):
            reject_constant(value)
        return result

    if not strict_numbers:
        return json.loads(data, object_pairs_hook=unique_object)
    return json.loads(
        data,
        object_pairs_hook=unique_object,
        parse_constant=reject_constant,
        parse_float=finite_float,
    )


def validate_scan_capture(events, losses, *, deferred):
    """Validate the native runner's two drain modes against each trace ring."""
    # Per-attempt drains cannot overflow: one attempt can publish at most one
    # new job, plus work from the previous job's tail. Deferred drain retains
    # exactly the first buffer of events on each lane, including hidden ones.
    streams = {
        lane: [
            (event, field)
            for event in events
            for field in records.get(event["status"], ())
        ]
        for lane, records in SCAN_TRACE_RECORDS.items()
    }
    if deferred is False and any(losses.values()):
        raise ValueError("per-attempt scan draining cannot lose trace records")
    missing_count = 0
    for lane, emitted in streams.items():
        missing = sum(
            field is not None and field not in event for event, field in emitted
        )
        if missing > losses[lane]:
            raise ValueError(f"{lane} trace loss does not cover missing timestamps")
        missing_count += missing
    for lane, emitted in streams.items():
        # Older binaries did not record their drain setting. Their loss
        # vector must fit either scheme; it does not certify the setting.
        if deferred is True or (deferred is None and any(losses.values())):
            if losses[lane] != max(0, len(emitted) - SCAN_TRACE_CAPACITY):
                raise ValueError(f"{lane} trace loss does not match the emitted buffer")
        retained = len(emitted) - losses[lane]
        for index, (event, field) in enumerate(emitted):
            if field is not None and (field in event) != (index < retained):
                raise ValueError(
                    f"{lane} trace retention cannot explain {field} for offer {event['id']}"
                )
    return missing_count


def validate_scan_resources(resources, expected_payload):
    """Check the Linux native runner's counters before using them in a score."""
    if not isinstance(resources, dict):
        raise ValueError("expected native resource counters and payload capacity")
    payload_field = "resident_payload_capacity_bytes"
    payload = resources.get(payload_field)
    if type(payload) is not int or payload != expected_payload:
        raise ValueError(
            "native scan payload capacity does not match fixture allocation"
        )
    counters = {
        "pre_serialization_cpu_ns",
        "peak_process_rss_bytes",
        "measurement_minor_faults",
        "measurement_major_faults",
    }
    for field in sorted(counters):
        value = resources.get(field)
        if type(value) is not int or not 0 <= value <= NATIVE_SIGNED_MAX:
            raise ValueError(f"{field} must be a nonnegative native integer")
    if resources.keys() != counters | {payload_field}:
        raise ValueError("unexpected native resource field")


def validate_accounted_run(trace, run):
    """Reconcile the native fixture with admission, delivery and trace records."""
    validate_ledger(trace)
    offers = trace["offers"]
    cutoff = trace["window_ns"]
    lost_records = run["lost_records"]
    losses = run["trace_losses"]
    if (
        type(lost_records) is not int
        or not isinstance(losses, dict)
        or losses.keys() != SCAN_TRACE_RECORDS.keys()
        or any(type(count) is not int or count < 0 for count in losses.values())
        or sum(losses.values()) != lost_records
    ):
        raise ValueError("trace loss counters do not reconcile")

    by_id = {}
    for event in run["events"]:
        job_id = event["id"]
        if type(job_id) is not int or not 0 <= job_id < len(offers) or job_id in by_id:
            raise ValueError(f"duplicate or unknown disposition ID: {job_id}")
        by_id[job_id] = event
    if len(by_id) != len(offers):
        raise ValueError("missing authoritative offer dispositions")

    events = [by_id[offer["id"]] for offer in offers]
    timestamps = {"submit_ns", "decision_ns", "reject_ns", "finish_ns", *SCAN_LIFECYCLE}
    counts = dict.fromkeys(("unsubmitted", "completed", "rejected"), 0)
    previous_decision = 0
    slot_callback_entry = None
    for offer, event in zip(offers, events):
        job_id = offer["id"]
        status = event["status"]
        present = timestamps & event.keys()
        if "expire_ns" in event:
            raise ValueError(f"unexpected expiration for offer {job_id}")
        if any(
            type(event[key]) is not int or not 0 <= event[key] <= NATIVE_SIGNED_MAX
            for key in present
        ):
            raise ValueError(f"invalid native timestamp for offer {job_id}")
        code = event.get("rejection_code")
        if status == "rejected":
            if type(code) is not int or code not in (CONTENDED, FRONTIER_EXHAUSTED):
                raise ValueError(
                    f"invalid or missing rejection code for offer {job_id}"
                )
        elif "rejection_code" in event:
            raise ValueError(f"unexpected rejection code for offer {job_id}")

        match status:
            case "unsubmitted":
                valid = not present
            case "completed" | "rejected":
                submit, decision = (
                    event.get("submit_ns", -1),
                    event.get("decision_ns", -1),
                )
                if counts["unsubmitted"]:
                    raise ValueError(
                        f"offer {job_id} submitted after an unsubmitted offer"
                    )
                if submit < previous_decision:
                    raise ValueError(f"overlapping submission for offer {job_id}")
                previous_decision = decision
                valid = offer["offer_ns"] <= submit < cutoff and submit <= decision
                if status == "completed":
                    finish = event.get("finish_ns", -1)
                    observed = [event[key] for key in SCAN_LIFECYCLE if key in event]
                    chain = [submit, *observed, finish]
                    valid &= chain == sorted(chain) and "reject_ns" not in present
                    valid &= event.get("accept_ns", submit) <= decision
                    # The prior callback starts before the slot is released.
                    # Every upper bound on this acceptance must be at least
                    # that late, even if acceptance and CPU timestamps were lost.
                    if (
                        valid
                        and slot_callback_entry is not None
                        and min(decision, *observed, finish) < slot_callback_entry
                    ):
                        raise ValueError(
                            f"managed slot still occupied at acceptance or execution of offer {job_id}"
                        )
                    slot_callback_entry = finish
                else:
                    rejection = event.get("reject_ns", submit)
                    valid &= submit <= rejection <= decision
                    valid &= not present.intersection((*SCAN_LIFECYCLE, "finish_ns"))
                    if code == FRONTIER_EXHAUSTED:
                        if slot_callback_entry is None:
                            raise ValueError(
                                f"frontier exhausted with no possible slot owner for offer {job_id}"
                            )
                    else:
                        # Contention follows slot acquisition and the temporary
                        # slot is released before returning. Even if the trace
                        # stamp was lost, a later attempt starts with it free.
                        if slot_callback_entry is not None:
                            valid &= slot_callback_entry <= event.get(
                                "reject_ns", decision
                            )
                        slot_callback_entry = None
            case _:
                valid = False
        if not valid:
            raise ValueError(f"invalid timestamps or disposition for offer {job_id}")
        counts[status] += 1

    drain_field = "deferred_trace_drain"
    if drain_field in run and type(run[drain_field]) is not bool:
        raise ValueError("invalid native scan trace drain setting")
    missing_trace = validate_scan_capture(events, losses, deferred=run.get(drain_field))

    delivered = counts["completed"]  # Exact final delivery, including drain.
    expected_counts = {
        "offered": delivered + counts["rejected"],
        "accepted": delivered,
        "rejected": counts["rejected"],
        "delivered": delivered,
    }
    runtime_counts = run["runtime_counts"]
    if runtime_counts != expected_counts or any(
        type(count) is not int for count in runtime_counts.values()
    ):
        raise ValueError("dispositions do not match runtime counters")

    scan_bytes = trace["elements"] * 4  # Native binary32 input and output.
    expected_work = {
        "kind": "split-avx2-affine-f32",
        "scale": 2,
        "bias": 1,
        "bytes_read_per_scan": scan_bytes,
        "bytes_written_per_scan": scan_bytes,
        "verified_scans": delivered,
    }
    work = run.get("work")
    if (
        not isinstance(work, dict)
        or work.keys() != expected_work.keys()
        or any(
            work[key] != value or type(work[key]) is not type(value)
            for key, value in expected_work.items()
        )
    ):
        raise ValueError(
            "native scan work metadata does not match fixture or deliveries"
        )

    validate_scan_resources(
        run.get("resources"), trace["buffer_elements"] * 4 + len(offers) * scan_bytes
    )
    return missing_trace


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("run", type=Path)
    args = parser.parse_args()
    try:
        trace_bytes = args.trace.read_bytes()
        run = read_json(args.run.read_bytes())
        if run["trace_sha256"] != hashlib.sha256(trace_bytes).hexdigest():
            raise ValueError("run trace hash does not match input")
        trace = read_json(trace_bytes)
        offers = trace["offers"]
        events = run["events"]
        cutoff = trace["window_ns"]
        accounting = run.get("accounting")
        authoritative = accounting == "authoritative-v1"
        if authoritative:
            missing_trace = validate_accounted_run(trace, run)
        elif accounting is None and trace.get("split") != NATIVE_SCAN_SPLIT:
            validate_events(offers, events, cutoff)
        else:
            raise ValueError("unsupported or missing authoritative accounting format")
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(str(error))
    overall = summarize(offers, events, cutoff, authoritative=authoritative)
    # p99 is suppressed for comparative claims below the sample floor. For
    # capture quality, count lags above the gate directly using integer ranks.
    scheduled_by_id = {offer["id"]: offer["offer_ns"] for offer in offers}
    late_offers = sum(
        event["submit_ns"] - scheduled_by_id[event["id"]] > 250_000
        for event in events
        if "submit_ns" in event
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
            authoritative=authoritative,
        )
    resources = run["resources"]
    on_time = overall["on_time"]
    resources["cpu_seconds_per_on_time_completion"] = (
        resources["pre_serialization_cpu_ns"] / SECOND_NS / on_time if on_time else None
    )
    provenance = {}
    if authoritative:
        provenance = {
            key: run[key]
            for key in ("accounting", "trace_losses", "runtime_counts", "work")
        }
        provenance["missing_trace_timestamps"] = missing_trace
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
                **provenance,
            },
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
