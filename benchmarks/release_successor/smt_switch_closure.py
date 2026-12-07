"""Bounded offline scheduler-current residency from a trusted switch recorder.

The caller authenticates the recorder, boot/run and task lifetimes independently.
Intervals cover only supplied CPUs. The caller must independently verify all
permitted placement and a common PID and time namespace, or exact mappings.
This does not prove execution through interrupts, eligibility, or custody.
"""

import hashlib
import json
import re

MAX_BYTES = 16 * 1024 * 1024
MAX_RECORDS = 200000
MAX_CPUS = 256
MAX_CPU_ID = 1048575
MAX_TASKS = 512


def _pairs(pairs):
    value = {}
    for key, item in pairs:
        if key in value:
            raise ValueError("duplicate member")
        value[key] = item
    return value


def _nonfinite(_):
    raise ValueError("nonfinite value")


def _integer(value, low=0, high=2**63 - 1):
    return type(value) is int and low <= value <= high


def inspect(
    raw,
    sha256,
    *,
    run_id,
    boot_id,
    tasks,
    cpus,
    start_ns,
    end_ns,
    max_bytes,
    max_records
):
    """Return half-open scheduler-current intervals for independently bound tasks.

    tasks maps positive TIDs to {pid, start_ns, end_ns}; lifetimes must strictly
    contain the window. CPUs and bounds are independently authenticated. The
    recorder attests complete, unfiltered, loss-free coverage and boundary
    state; hashes alone do not authenticate that assertion. Simultaneous switch
    timestamps are rejected as ambiguous. CPU 0 is valid; task 0 is idle.
    """
    if (
        type(raw) is not bytes
        or type(sha256) is not str
        or re.fullmatch(r"[0-9a-f]{64}", sha256) is None
        or type(max_bytes) is not int
        or not 0 < max_bytes <= MAX_BYTES
        or not 0 < len(raw) <= max_bytes
        or hashlib.sha256(raw).hexdigest() != sha256
        or type(max_records) is not int
        or not 0 < max_records <= MAX_RECORDS
        or type(run_id) is not str
        or not run_id
        or type(boot_id) is not str
        or not boot_id
        or not _integer(start_ns)
        or not _integer(end_ns)
        or start_ns >= end_ns
        or type(cpus) is not list
        or not 0 < len(cpus) <= MAX_CPUS
        or any(not _integer(cpu, 0, MAX_CPU_ID) for cpu in cpus)
        or cpus != sorted(set(cpus))
        or type(tasks) is not dict
        or not 0 < len(tasks) <= MAX_TASKS
    ):
        raise ValueError("invalid independent residency inputs")
    for tid, task in tasks.items():
        if (
            not _integer(tid, 1, 2**31 - 1)
            or type(task) is not dict
            or set(task) != {"pid", "start_ns", "end_ns"}
            or not _integer(task["pid"], 1, 2**31 - 1)
            or not _integer(task["start_ns"])
            or not _integer(task["end_ns"])
            or not task["start_ns"] < start_ns < end_ns < task["end_ns"]
        ):
            raise ValueError("invalid independent task lifetime")
    try:
        obj = json.loads(raw, object_pairs_hook=_pairs, parse_constant=_nonfinite)
        fields = {
            "format",
            "clock",
            "run_id",
            "boot_id",
            "start_ns",
            "end_ns",
            "cpus",
            "tasks",
            "coverage",
            "events",
        }
        if (
            type(obj) is not dict
            or set(obj) != fields
            or obj["format"] != "smt-switch-closure-v1"
            or obj["clock"] != "CLOCK_MONOTONIC"
            or obj["run_id"] != run_id
            or obj["boot_id"] != boot_id
            or type(obj["start_ns"]) is not int
            or obj["start_ns"] != start_ns
            or type(obj["end_ns"]) is not int
            or obj["end_ns"] != end_ns
            or obj["cpus"] != cpus
            or any(type(c) is not int for c in obj["cpus"])
            or obj["tasks"] != [{"tid": tid, **tasks[tid]} for tid in sorted(tasks)]
            or json.dumps(obj["tasks"], sort_keys=True)
            != json.dumps(
                [{"tid": tid, **tasks[tid]} for tid in sorted(tasks)], sort_keys=True
            )
        ):
            raise ValueError("residency identity mismatch")
        coverage = obj["coverage"]
        if (
            type(coverage) is not list
            or len(coverage) != len(cpus)
            or any(
                type(row) is not dict
                or set(row)
                != {
                    "cpu",
                    "initial_tid",
                    "final_tid",
                    "complete",
                    "unfiltered",
                    "producer_loss",
                    "normalization_loss",
                }
                for row in coverage
            )
        ):
            raise ValueError("invalid coverage")
        current = {}
        for cpu, row in zip(cpus, coverage, strict=True):
            if (
                type(row["cpu"]) is not int
                or row["cpu"] != cpu
                or not _integer(row["initial_tid"], 0, 2**31 - 1)
                or not _integer(row["final_tid"], 0, 2**31 - 1)
                or row["complete"] is not True
                or row["unfiltered"] is not True
                or type(row["producer_loss"]) is not int
                or row["producer_loss"] != 0
                or type(row["normalization_loss"]) is not int
                or row["normalization_loss"] != 0
            ):
                raise ValueError("incomplete switch coverage")
            current[cpu] = row["initial_tid"]
        active = {}
        intervals = {tid: [] for tid in tasks}
        for cpu, tid in current.items():
            if tid in tasks:
                if tid in active:
                    raise ValueError("task runs on multiple CPUs")
                active[tid] = (cpu, start_ns)
        events = obj["events"]
        if type(events) is not list or len(events) > max_records:
            raise ValueError("switch record bound exceeded")
        last_time = start_ns
        for sequence, event in enumerate(events):
            if (
                type(event) is not dict
                or set(event) != {"seq", "time_ns", "cpu", "prev_tid", "next_tid"}
                or type(event["seq"]) is not int
                or event["seq"] != sequence
                or not _integer(event["time_ns"])
                or not last_time < event["time_ns"] < end_ns
                or type(event["cpu"]) is not int
                or event["cpu"] not in current
                or not _integer(event["prev_tid"], 0, 2**31 - 1)
                or not _integer(event["next_tid"], 0, 2**31 - 1)
                or event["prev_tid"] != current[event["cpu"]]
                or event["prev_tid"] == event["next_tid"]
            ):
                raise ValueError("invalid switch chronology")
            cpu, previous, following, now = (
                event["cpu"],
                event["prev_tid"],
                event["next_tid"],
                event["time_ns"],
            )
            if previous in tasks:
                owner, begin = active.pop(previous)
                if owner != cpu:
                    raise ValueError("invalid task residency")
                intervals[previous].append([cpu, begin, now])
            if following in tasks:
                if following in active:
                    raise ValueError("task runs on multiple CPUs")
                active[following] = (cpu, now)
            current[cpu] = following
            last_time = now
        if any(
            current[cpu] != row["final_tid"]
            for cpu, row in zip(cpus, coverage, strict=True)
        ):
            raise ValueError("missing terminal switch closure")
        for tid, (cpu, begin) in active.items():
            intervals[tid].append([cpu, begin, end_ns])
        return {
            "format": "smt-scheduler-current-residency-v1",
            "switch_sha256": sha256,
            "cpus": list(cpus),
            "run_id": run_id,
            "boot_id": boot_id,
            "start_ns": start_ns,
            "end_ns": end_ns,
            "tasks": [
                {"tid": tid, "intervals": intervals[tid]} for tid in sorted(tasks)
            ],
        }
    except (
        KeyError,
        TypeError,
        UnicodeError,
        json.JSONDecodeError,
        RecursionError,
    ) as error:
        raise ValueError("malformed switch artifact") from error
