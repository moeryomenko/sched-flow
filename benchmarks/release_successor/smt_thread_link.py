"""Pinned native SMT payload thread and Linux clock linkage diagnostic.

PID/TID and CLOCK_MONOTONIC values are relative to the producer's namespaces.
External trace correlation requires an independently authenticated common PID
and time namespace or an exact mapping. This does not establish residency.
"""

import copy

import smt_block
import smt_payload

MAX_TASKS = 1_000_000
MAX_TIME = (1 << 63) - 1
MAX_PID = (1 << 31) - 1


def inspect(raw, capture_sha256, controls, mixed, approved_policies, *, max_tasks):
    """Verify one independently pinned mixed block and its thread linkage.

    Inputs and the graph commitment are independently authenticated by the
    caller. The producer's monotonic measurement bounds and each payload's
    start/end use CLOCK_MONOTONIC directly. Returned task links are bounded by
    max_tasks and provide no evidence that a task ran continuously.
    """
    if (
        type(max_tasks) is not int
        or not 0 < max_tasks <= MAX_TASKS
        or type(approved_policies) not in (tuple, list, set, frozenset)
        or not 0 < len(approved_policies) <= 2
        or any(
            type(policy) is not str or policy not in ("fixed1", "fixed2")
            for policy in approved_policies
        )
    ):
        raise ValueError("invalid thread-link task or policy bound")
    smt_payload.project_mixed(controls, mixed)
    controls, mixed, approved_policies = copy.deepcopy(
        (controls, mixed, approved_policies)
    )
    block = smt_block.verified_block(raw, capture_sha256, controls, approved_policies)
    smt_payload.verify_mixed(block, mixed)
    link = block.get("thread_link")
    if (
        type(link) is not dict
        or set(link) != {"thread_link_version", "thread_clock", "thread_pid"}
        or type(link["thread_link_version"]) is not int
        or link["thread_link_version"] != 1
        or link["thread_clock"] != "CLOCK_MONOTONIC"
        or type(link["thread_pid"]) is not int
        or not 0 < link["thread_pid"] <= MAX_PID
    ):
        raise ValueError("invalid or missing SMT thread-link clock and process")
    start, end = block["measurement_window_ns"]
    if (
        any(
            type(value) is not int or not 0 < value <= MAX_TIME
            for value in (start, end)
        )
        or start >= end
    ):
        raise ValueError("invalid SMT monotonic measurement window")
    tasks = []
    for row in block["offers"]:
        if row["type"] != "task":
            continue
        pid, tid, exit_tid = (
            row.get(k) for k in ("thread_pid", "thread_tid", "thread_exit_tid")
        )
        low, high = row["started_ns"], row["ended_ns"]
        if (
            type(pid) is not int
            or pid != link["thread_pid"]
            or type(tid) is not int
            or not 0 < tid <= MAX_PID
            or type(exit_tid) is not int
            or exit_tid != tid
            or type(low) is not int
            or type(high) is not int
            or not 0 < low < high <= MAX_TIME
        ):
            raise ValueError("invalid SMT payload thread or endpoint")
        if len(tasks) >= max_tasks:
            raise ValueError("SMT thread-link task bound exceeded")
        tasks.append(
            dict(
                core=row["core"],
                offer=row["offer"],
                generation=row["generation"],
                cpu=row["entry_cpu"],
                pid=pid,
                tid=tid,
                start_ns=low,
                end_ns=high,
            )
        )
    if not tasks:
        raise ValueError("SMT thread link has no observed payload")
    return dict(
        format="successor-smt-thread-link-v1",
        capture_sha256=capture_sha256,
        clock="CLOCK_MONOTONIC",
        namespace="producer-relative-unverified",
        pid=link["thread_pid"],
        measurement_start_ns=start,
        measurement_end_ns=end,
        tasks=tasks,
    )
