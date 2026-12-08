"""Attribute one scheduler operation against a loss-free monotonic task trace."""

from dataclasses import dataclass


@dataclass(frozen=True)
class Event:
    timestamp_ns: int
    # switch_out_runnable includes preemption; switch_out_blocked includes sleep.
    kind: str


def decompose(operation, events, *, trace_start_ns, trace_end_ns, lost_records):
    """Use one worker TID's event stream, ordered as captured.

    The caller must establish the clock, TID identity and whole-trace loss count.
    The operation must have been handed to the traced worker at dispatch.
    A trace transition must establish worker state before attribution starts.
    """
    submit, eligible, dispatch, start, end, completion = (
        operation[key]
        for key in (
            "submit_ns",
            "eligible_ns",
            "dispatch_ns",
            "start_ns",
            "end_ns",
            "finish_ns",
        )
    )
    if not (
        trace_start_ns
        <= submit
        <= eligible
        <= dispatch
        <= start
        <= end
        <= completion
        <= trace_end_ns
    ):
        raise ValueError("trace coverage or runtime timestamps are inconsistent")
    if type(lost_records) is not int or lost_records != 0:
        raise ValueError("scheduler attribution requires verified zero trace loss")

    state = None
    cursor = previous = trace_start_ns
    pending_markers = {dispatch, start, end}
    dispatch_delay = preemption_delay = running = blocked = 0

    def attribute(stop):
        nonlocal dispatch_delay, preemption_delay, running, blocked
        pre_start = max(0, min(stop, start) - max(cursor, dispatch))
        during_body = max(0, min(stop, end) - max(cursor, start))
        if (pre_start or during_body) and state is None:
            raise ValueError("worker state is unknown in the attribution window")
        if state == "runnable":
            dispatch_delay += pre_start
            preemption_delay += during_body
        elif state == "running":
            running += during_body
            pending_markers.difference_update(
                mark for mark in (dispatch, start, end) if cursor <= mark <= stop
            )
        elif state == "blocked":
            blocked += during_body

    for event in events:
        if not previous <= event.timestamp_ns <= trace_end_ns:
            raise ValueError("scheduler events are out of order or out of bounds")
        previous = event.timestamp_ns
        if event.kind == "migrate":
            continue
        attribute(event.timestamp_ns)
        cursor = event.timestamp_ns
        if event.kind == "wakeup":
            if state not in (None, "blocked", "runnable"):
                raise ValueError("running worker received an incompatible wakeup")
            state = "runnable"
        elif event.kind == "switch_in":
            if state not in (None, "runnable"):
                raise ValueError("worker switched in without runnable state")
            state = "running"
        elif event.kind in ("switch_out_runnable", "switch_out_blocked"):
            if state not in (None, "running"):
                raise ValueError("worker switched out without running state")
            state = "runnable" if event.kind == "switch_out_runnable" else "blocked"
        else:
            raise ValueError("unknown scheduler transition")
    attribute(trace_end_ns)
    if pending_markers:
        raise ValueError("native worker marker falls outside running state")
    if blocked:
        raise ValueError("worker blocked inside the measured execution body")
    return {
        "unit": "ns",
        "runtime_wait": start - submit - dispatch_delay,
        "os_scheduler_wait": dispatch_delay + preemption_delay,
        "execution_time": running,
        "completion_delivery": completion - end,
        "total_latency": completion - submit,
    }
