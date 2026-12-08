"""Join verified saturated-SMT worker receipts to a common-clock perf trace."""

from bisect import bisect_left, bisect_right
from statistics import median

from scheduler_latency import decompose
from scheduler_trace import decode

METRICS = (
    "runtime_wait",
    "os_scheduler_wait",
    "execution_time",
    "completion_delivery",
    "total_latency",
)


def join(
    trial, tasks, transcript, *, trace_start_ns, trace_end_ns, lost_records, namespace
):
    """Use audited native task rows and externally verified trace coverage.

    Namespace attestation must come from the capture environment.
    The dispatched callback runs on the fabric worker prior to its payload.
    """
    if (
        namespace != "common-pid-and-monotonic"
        or trial.get("thread_link_version") != 1
        or trial.get("thread_clock") != "CLOCK_MONOTONIC"
        or type(trial.get("thread_pid")) is not int
        or trial["thread_pid"] <= 0
    ):
        raise ValueError("unverified producer thread identity or namespace")
    if not tasks:
        raise ValueError("no verified completed operations")
    by_tid = {}
    seen = set()
    for task in tasks:
        tid = task["thread_tid"]
        if (
            task["type"] != "task"
            or task["valid"] is not True
            or task["thread_pid"] != trial["thread_pid"]
            or type(tid) is not int
            or tid <= 0
            or task["thread_exit_tid"] != tid
            or task["class"] not in ("ts", "ves")
        ):
            raise ValueError("invalid native worker linkage")
        identity = (task["core"], task["offer"], task["generation"])
        if identity in seen:
            raise ValueError("duplicated native operation")
        seen.add(identity)
        by_tid.setdefault(tid, []).append(task)
    streams = decode(transcript, by_tid)
    receipts = []
    for tid, items in by_tid.items():
        events = [event for event in streams[tid] if event.kind != "migrate"]
        times = [event.timestamp_ns for event in events]
        if times and not trace_start_ns <= times[0] <= times[-1] <= trace_end_ns:
            raise ValueError("scheduler event lies outside recorded trace coverage")
        previous_end = trace_start_ns
        for item in sorted(items, key=lambda row: row["dispatched_ns"]):
            if item["dispatched_ns"] < previous_end:
                raise ValueError("one worker has overlapping native execution receipts")
            previous_end = item["ended_ns"]
            stamps = {
                "submit_ns": item["submitted_ns"],
                # Admission is a lower bound for eligibility in this receipt.
                "eligible_ns": item["accepted_ns"],
                "dispatch_ns": item["dispatched_ns"],
                "start_ns": item["started_ns"],
                "end_ns": item["ended_ns"],
                "finish_ns": item["retired_ns"],
            }
            lower = max(0, bisect_left(times, stamps["dispatch_ns"]) - 1)
            upper = bisect_right(times, stamps["end_ns"])
            evidence = decompose(
                stamps,
                events[lower:upper],
                trace_start_ns=trace_start_ns,
                trace_end_ns=trace_end_ns,
                lost_records=lost_records,
            )
            receipts.append(
                {
                    "class": item["class"],
                    "core": item["core"],
                    "offer": item["offer"],
                    "generation": item["generation"],
                    "worker_tid": tid,
                    **evidence,
                }
            )
    by_class = {}
    for kind in sorted({receipt["class"] for receipt in receipts}):
        rows = [receipt for receipt in receipts if receipt["class"] == kind]
        by_class[kind] = {
            "samples": len(rows),
            "median_ns": {key: median([row[key] for row in rows]) for key in METRICS},
        }
    return {
        "schema_version": 1,
        "execution_mode": "diagnostic",
        "clock_source": "CLOCK_MONOTONIC",
        "completion_boundary": "native-terminal-callback",
        "operations": receipts,
        "by_class": by_class,
    }
