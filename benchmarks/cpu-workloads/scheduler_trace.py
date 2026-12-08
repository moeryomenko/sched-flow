"""Decode scheduler tracepoints emitted by perf script with nanosecond time."""

from pathlib import Path
import re
import sys

from scheduler_latency import Event

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from profiling import record_command

EVENTS = (
    "sched:sched_switch",
    "sched:sched_wakeup",
    "sched:sched_wakeup_new",
    "sched:sched_migrate_task",
)
LINE = re.compile(
    r"(?P<seconds>\d+)\.(?P<nanos>\d{9}):\s+"
    r"(?P<event>sched:sched_\w+):\s+(?P<body>.+)"
)
LOST = re.compile(r"\b(?:PERF_RECORD_LOST(?:_SAMPLES)?|lost\s+\d+\s+events?)\b", re.I)


def scheduler_record_command(output, cpus, argv):
    if not cpus:
        raise ValueError("scheduler recording requires explicit CPU coverage")
    command = record_command(output, EVENTS, argv, cpus=cpus)
    command[2:2] = ["--clockid", "CLOCK_MONOTONIC"]
    return command


def fields(body, pattern):
    match = re.search(pattern, body)
    if not match:
        raise ValueError("malformed scheduler tracepoint payload")
    return match.groups()


def decode(lines, worker_tids):
    """Parse dedicated perf script -F time,event,trace --ns --show-lost-events output."""
    streams = {tid: [] for tid in worker_tids}
    previous = -1
    for line in lines:
        if not line.strip():
            continue
        if LOST.search(line):
            raise ValueError("perf reported trace loss")
        match = LINE.fullmatch(line.strip())
        if not match or match["event"] not in EVENTS:
            raise ValueError("unexpected scheduler trace record")
        time_ns = int(match["seconds"]) * 10**9 + int(match["nanos"])
        if time_ns < previous:
            raise ValueError("scheduler trace records are out of order")
        previous = time_ns
        event, body = match["event"], match["body"]
        if event == "sched:sched_switch":
            prev, state, following = fields(
                body,
                r"\bprev_pid=(\d+)\s+prev_prio=-?\d+\s+prev_state=(\S+).*?\bnext_pid=(\d+)",
            )
            state = "runnable" if state in ("R", "R+") else "blocked"
            transitions = (
                (int(prev), "switch_out_" + state),
                (int(following), "switch_in"),
            )
        else:
            (tid,) = fields(body, r"\bpid=(\d+)\s+prio=")
            transitions = (
                (
                    int(tid),
                    "migrate" if event == "sched:sched_migrate_task" else "wakeup",
                ),
            )
        for tid, kind in transitions:
            if tid in streams:
                streams[tid].append(Event(time_ns, kind))
    return streams
