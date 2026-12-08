"""Checked arithmetic for diagnostic producer timing; not a release scorer."""

import argparse
import csv
import json
import os
from pathlib import Path
import re
import subprocess
import sys

MIN = -(2**63)
MAX = 2**63 - 1


def checked(value):
    if type(value) is not int or not MIN <= value <= MAX:
        raise ValueError("missing or out-of-range timestamp")
    return value


def clock_interval(before, steady, after, target):
    before, steady, after, target = map(checked, (before, steady, after, target))
    if before < 0 or before > after:
        raise ValueError("invalid monotonic bracket")
    delta = checked(target - steady)
    return checked(before + delta), checked(after + delta)


def episode(deadline, target, wake, switch_in, wait_return, submit):
    deadline, target, wake, switch_in, wait_return, submit = map(
        checked, (deadline, target, wake, switch_in, wait_return, submit)
    )
    if not target <= wake <= switch_in <= wait_return <= submit:
        raise ValueError("invalid or unmatched blocking episode")
    return tuple(
        checked(value)
        for value in (
            wake - target,
            target - deadline,
            switch_in - wake,
            wait_return - switch_in,
            submit - wait_return,
        )
    )


def spillover(begin, deadline):
    return max(0, checked(checked(begin) - checked(deadline)))


def interval_sub(left, right):
    return checked(left[0] - right[1]), checked(left[1] - right[0])


def interval_add(left, right):
    return checked(left[0] + right[0]), checked(left[1] + right[1])


_SCRIPT_EVENT = re.compile(
    r"^\s*.*?\s+(?P<pid>\d+)/(?P<tid>\d+)\s+"
    r"\[(?P<cpu>\d+)\]\s+(?P<time>\d+\.\d+):\s+"
    r"(?P<event>sched:sched_\w+):\s*(?P<payload>.*)$"
)
_FIELD = re.compile(r"(?P<name>[a-z_]+)=(?P<value>[^\s]+)")


def parse_trace(text, pid, tid, boot_id, capture_start=None, capture_finish=None):
    """Parse perf script --ns output, retaining target events across CPUs."""
    try:
        with open("/proc/sys/kernel/random/boot_id", encoding="ascii") as source:
            current_boot = source.read().strip()
    except OSError as error:
        raise ValueError(f"cannot verify trace namespace identity: {error}") from error
    if boot_id != current_boot:
        raise ValueError("trace and producer boot IDs differ")
    events = []
    seen_tids = set()
    observed_process_ids = set()
    first_trace_time = None
    last_trace_time = None
    exited_after_capture = False
    for line in text.splitlines():
        if "LOST" in line.upper() or "lost event" in line.lower():
            raise ValueError("trace contains lost records")
        match = _SCRIPT_EVENT.match(line)
        if not match:
            continue
        fields = {
            item["name"]: item["value"] for item in _FIELD.finditer(match["payload"])
        }
        event = match["event"]
        timestamp = round(float(match["time"]) * 1_000_000_000)
        first_trace_time = (
            timestamp if first_trace_time is None else min(first_trace_time, timestamp)
        )
        last_trace_time = (
            timestamp if last_trace_time is None else max(last_trace_time, timestamp)
        )
        current_pid, current_tid = int(match["pid"]), int(match["tid"])
        if current_tid == tid:
            observed_process_ids.add(current_pid)
        if event.endswith("sched_process_exit") and int(fields.get("pid", -1)) == tid:
            if (
                capture_start is None
                or capture_finish is None
                or capture_start <= timestamp <= capture_finish
            ):
                seen_tids.add(tid)
            if capture_finish is not None and timestamp >= capture_finish:
                exited_after_capture = True
        if event.endswith("sched_switch"):
            prev_pid, next_pid = int(fields.get("prev_pid", -1)), int(
                fields.get("next_pid", -1)
            )
            if prev_pid == tid:
                state = fields.get("prev_state")
                runnable = state in ("R", "R+")
                events.append(
                    {
                        "time": timestamp,
                        "kind": "switch_out",
                        "state": state,
                        "runnable": runnable,
                        "cpu": int(match["cpu"]),
                    }
                )
            if next_pid == tid:
                events.append(
                    {"time": timestamp, "kind": "switch_in", "cpu": int(match["cpu"])}
                )
        elif (
            event.endswith(("sched_wakeup", "sched_waking"))
            and int(fields.get("pid", -1)) == tid
        ):
            events.append(
                {
                    "time": timestamp,
                    "kind": event.rsplit("_", 1)[-1],
                    "cpu": int(match["cpu"]),
                }
            )
    if seen_tids:
        raise ValueError("producer TID exited during capture")
    if observed_process_ids and observed_process_ids != {pid}:
        raise ValueError("producer PID differs across trace and capture namespaces")
    if (
        capture_start is not None
        and first_trace_time is not None
        and first_trace_time > capture_start
    ):
        raise ValueError("trace started after producer capture")
    if capture_finish is not None and not exited_after_capture:
        raise ValueError("trace does not include producer exit after capture")
    if not events:
        raise ValueError("trace has no events for producer TID")
    return sorted(events, key=lambda event: event["time"])


def attribute_wait(events, begin, target, wait_return, submit):
    """Return a scheduler decomposition only for a complete blocked episode."""
    candidates = [event for event in events if begin <= event["time"] <= wait_return]
    outs = [event for event in candidates if event["kind"] == "switch_out"]
    if not outs:
        return None
    switch_out = outs[-1]
    if switch_out["runnable"]:
        return {
            "preempted": True,
            "wakeup_delay_ns": None,
            "runnable_delay_ns": None,
            "cpu_in": None,
            "cpu_out": switch_out["cpu"],
        }
    wakeups = [
        event
        for event in events
        if event["kind"] == "wakeup"
        and switch_out["time"] <= event["time"] <= wait_return
    ]
    switch_ins = [
        event
        for event in events
        if event["kind"] == "switch_in"
        and switch_out["time"] <= event["time"] <= wait_return
    ]
    if len(wakeups) != 1 or len(switch_ins) != 1:
        return None
    wake, switch_in = wakeups[0], switch_ins[0]
    if (
        not switch_out["time"]
        <= wake["time"]
        <= switch_in["time"]
        <= wait_return
        <= submit
    ):
        return None
    return {
        "preempted": False,
        "switch_out_ns": switch_out["time"],
        "wakeup_ns": wake["time"],
        "switch_in_ns": switch_in["time"],
        "wakeup_delay_ns": checked(wake["time"] - target),
        "runnable_delay_ns": checked(switch_in["time"] - wake["time"]),
        "cpu_out": switch_out["cpu"],
        "cpu_in": switch_in["cpu"],
        "migrated": switch_out["cpu"] != switch_in["cpu"],
    }


def integrate_thread(events, start, finish):
    """Integrate producer running, runnable, and blocked states over capture."""
    state = None
    last_transition = None
    cpu = None
    totals = {"running": 0, "runnable": 0, "blocked": 0}
    migrations = 0
    switches = 0
    for event in events:
        time = event["time"]
        if time > finish:
            break
        kind = event["kind"]
        if kind == "switch_in":
            if state == "running":
                raise ValueError("duplicate producer switch-in")
            if state is not None and time < start:
                pass
            elif state is not None and last_transition is not None:
                totals[state] += max(0, min(time, finish) - max(last_transition, start))
            if cpu is not None and cpu != event["cpu"]:
                migrations += 1
            cpu = event["cpu"]
            state = "running"
            last_transition = time
            switches += int(time >= start)
        elif kind == "switch_out":
            if state != "running":
                if time < start:
                    state = "runnable" if event["runnable"] else "blocked"
                    last_transition = time
                    cpu = event["cpu"]
                    continue
                raise ValueError("producer switch-out has no matching switch-in")
            if last_transition is not None:
                totals["running"] += max(
                    0, min(time, finish) - max(last_transition, start)
                )
            state = "runnable" if event["runnable"] else "blocked"
            last_transition = time
            cpu = event["cpu"]
            switches += int(time >= start)
        elif kind == "wakeup" and state == "blocked":
            if last_transition is not None:
                totals["blocked"] += max(
                    0, min(time, finish) - max(last_transition, start)
                )
            state = "runnable"
            last_transition = time
    if state is None:
        raise ValueError("trace cannot establish producer state at capture start")
    if last_transition is not None:
        totals[state] += max(0, finish - max(last_transition, start))
    if sum(totals.values()) != finish - start:
        raise ValueError("scheduler intervals do not cover producer capture")
    return {
        "running_ns": totals["running"],
        "runnable_ns": totals["runnable"],
        "blocked_ns": totals["blocked"],
        "switches": switches,
        "migrations": migrations,
        "running_includes_irq": True,
    }


def cpu_clock_crosscheck(running_ns, thread_cpu_ns):
    running_ns, thread_cpu_ns = map(checked, (running_ns, thread_cpu_ns))
    if running_ns < 0 or thread_cpu_ns < 0:
        raise ValueError("negative scheduler or thread CPU total")
    difference = checked(running_ns - thread_cpu_ns)
    return {
        "running_minus_thread_cpu_ns": difference,
        "consistent": difference >= 0,
    }


def perf_events(trace_path):
    header = subprocess.run(
        ["perf", "script", "-i", str(trace_path), "--header-only"],
        capture_output=True,
        text=True,
        timeout=30,
    )
    if header.returncode:
        raise ValueError(f"perf header read failed: {header.stderr.strip()}")
    required = {
        "sched:sched_wakeup",
        "sched:sched_switch",
        "sched:sched_waking",
        "sched:sched_process_exit",
    }
    present = {name for name in required if f"name = {name}," in header.stdout}
    if present != required or "clockid: monotonic (1)" not in header.stdout:
        raise ValueError("trace lacks required events or monotonic clock metadata")
    command = [
        "perf",
        "script",
        "-i",
        str(trace_path),
        "-D",
        "-F",
        "comm,pid,tid,cpu,time,event,trace",
        "--ns",
    ]
    result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    if result.returncode:
        raise ValueError(f"perf script failed: {result.stderr.strip()}")
    cpu_ids = {
        int(match.group(1)) for match in re.finditer(r"\[(\d+)\]", result.stdout)
    }
    online_text = Path("/sys/devices/system/cpu/online").read_text().strip()
    online_ids = set()
    for part in online_text.split(","):
        bounds = [int(value) for value in part.split("-")]
        online_ids.update(range(bounds[0], bounds[-1] + 1))
    loss_lines = [
        line
        for line in result.stdout.splitlines()
        if "PERF_RECORD_LOST" in line or "lost event" in line.lower()
    ]
    if loss_lines:
        raise ValueError("trace contains lost records")
    if not online_ids <= cpu_ids:
        raise ValueError("trace does not cover every online CPU")
    return result.stdout, {
        "clock": "monotonic",
        "required_events": sorted(required),
        "online_cpus": sorted(online_ids),
        "observed_cpus": sorted(cpu_ids),
        "cpu_coverage_complete": True,
        "lost_record_lines": loss_lines,
        "lost_records": 0,
    }


def analyze(records, trace_text=None, trace_metadata=None):
    groups = {
        name: []
        for name in (
            "meta",
            "start",
            "finish",
            "row",
            "offer",
            "cpu_sample",
            "context_switches",
            "schedstat",
        )
    }
    for record in records:
        if not record or not record[0].startswith("producer_diag_"):
            raise ValueError("unexpected diagnostic record")
        kind = record[0].removeprefix("producer_diag_")
        if kind not in groups:
            raise ValueError("unknown or failed diagnostic record")
        groups[kind].append(record)
    if any(len(groups[kind]) != 1 for kind in ("meta", "start", "finish")):
        raise ValueError("missing or duplicate capture metadata")
    if any(
        len(groups[kind]) > 1
        for kind in ("cpu_sample", "context_switches", "schedstat")
    ):
        raise ValueError("duplicate producer aggregate metadata")
    meta = groups["meta"][0]
    if len(meta) not in (17, 19) or meta[16] != "1" or meta[3] == "unavailable":
        raise ValueError("invalid or incomplete capture metadata")
    try:
        pid, tid = checked(int(meta[1])), checked(int(meta[2]))
        pid_ns, time_ns, process_start = map(int, meta[4:7])
        window, count, hold, recorded = map(int, meta[9:13])
        if min(pid, tid, pid_ns, time_ns, process_start, window) <= 0:
            raise ValueError("missing process identity")
        if not 0 <= recorded <= hold <= count:
            raise ValueError("invalid capture counts")
        if len(groups["row"]) != recorded or len(groups["offer"]) != count:
            raise ValueError("incomplete capture")
        offsets = []
        for kind in ("start", "finish"):
            row = groups[kind][0]
            if len(row) != 4:
                raise ValueError("invalid clock observation")
            before, steady, after = map(int, row[1:])
            offsets.append(clock_interval(before, steady, after, 0))
        offers = []
        for index, row in enumerate(groups["offer"]):
            if len(row) != 4 or int(row[1]) != index or row[3] not in ("0", "1"):
                raise ValueError("duplicate or missing planned offer")
            planned = checked(int(row[2]))
            if (
                planned < 0
                or planned >= window
                or (offers and planned < offers[-1]["planned_ns"])
            ):
                raise ValueError("invalid offer order")
            offers.append(
                {"id": index, "planned_ns": planned, "attempted": row[3] == "1"}
            )
        parsed = []
        origin = None
        previous = None
        for index, row in enumerate(groups["row"]):
            if len(row) not in (17, 19):
                raise ValueError("invalid timing record")
            values = list(map(int, row[1:]))
            (
                row_id,
                planned,
                begin,
                prepared,
                lo,
                steady,
                hi,
                target,
                wait,
                submit_lo,
                legacy,
                submit_hi,
                entry,
                returned,
                end,
                attempted,
                *pacing_values,
            ) = values
            spin_begin, spin_end = pacing_values if pacing_values else (-1, -1)
            if row_id != index or planned != offers[index]["planned_ns"]:
                raise ValueError("duplicate or mismatched timing record")
            if attempted not in (0, 1) or bool(attempted) != offers[index]["attempted"]:
                raise ValueError("attempt mismatch")
            if (spin_begin == -1) != (spin_end == -1) or (
                spin_begin >= 0 and not wait <= spin_begin <= spin_end
            ):
                raise ValueError("invalid hybrid spin interval")
            if not (
                0
                <= begin
                <= prepared
                <= lo
                <= hi
                <= wait
                <= submit_lo
                <= submit_hi
                <= end
            ):
                raise ValueError("invalid monotonic event ordering")
            if previous is not None and begin < previous:
                raise ValueError("overlapping producer records")
            if attempted and not submit_hi <= entry <= returned <= end:
                raise ValueError("invalid submission boundaries")
            if not attempted and (
                entry != -1 or returned != -1 or index + 1 != recorded
            ):
                raise ValueError("invalid cutoff record")
            current_origin = checked(target - planned)
            if origin is not None and origin != current_origin:
                raise ValueError("inconsistent steady origin")
            origin = current_origin
            offsets.append(clock_interval(lo, steady, hi, 0))
            parsed.append(values)
            previous = end
        lower = max(interval[0] for interval in offsets)
        upper = min(interval[1] for interval in offsets)
        if lower > upper:
            raise ValueError("ambiguous cross-clock offset")
        if any(offer["attempted"] for offer in offers[recorded:]):
            raise ValueError("unrecorded attempt")
        previous_end = None
        for values in parsed:
            (
                index,
                planned,
                begin,
                prepared,
                _,
                _,
                _,
                target,
                wait,
                submit_lo,
                legacy,
                submit_hi,
                entry,
                returned,
                end,
                attempted,
            ) = values[:16]
            deadline_lo, deadline_hi = checked(target + lower), checked(target + upper)
            item = offers[index]
            item.update(
                {
                    "deadline_monotonic_ns": [deadline_lo, deadline_hi],
                    "preparation_ns": checked(prepared - begin),
                    "begin_after_deadline_ns": [
                        spillover(begin, deadline_hi),
                        spillover(begin, deadline_lo),
                    ],
                    "prepared_after_deadline_ns": [
                        spillover(prepared, deadline_hi),
                        spillover(prepared, deadline_lo),
                    ],
                    "submit_lag_ns": checked(legacy - planned),
                    "submit_monotonic_ns": [submit_lo, submit_hi],
                    "wait_return_ns": wait,
                    "api_ns": checked(returned - entry) if attempted else None,
                    "bookkeeping_ns": checked(end - returned) if attempted else None,
                    "since_previous_end_ns": (
                        checked(begin - previous_end)
                        if previous_end is not None
                        else None
                    ),
                    "wakeup_delay_ns": None,
                    "runnable_delay_ns": None,
                    "residual_ns": None,
                }
            )
            previous_end = end
        trace_events = None
        trace_status = "UNSUPPORTED"
        producer_cpu_ns = None
        if groups["cpu_sample"]:
            row = groups["cpu_sample"][0]
            if len(row) != 3:
                raise ValueError("invalid CPU sample metadata")
            cpu_start, cpu_finish = map(int, row[1:])
            if cpu_start >= 0 and cpu_finish >= cpu_start:
                producer_cpu_ns = cpu_finish - cpu_start
        producer_context_switches = None
        if groups["context_switches"]:
            row = groups["context_switches"][0]
            if len(row) != 5:
                raise ValueError("invalid context-switch metadata")
            voluntary_start, involuntary_start, voluntary_end, involuntary_end = map(
                int, row[1:]
            )
            if (
                min(voluntary_start, involuntary_start, voluntary_end, involuntary_end)
                >= 0
            ):
                if (
                    voluntary_end < voluntary_start
                    or involuntary_end < involuntary_start
                ):
                    raise ValueError("context-switch counter decreased")
                producer_context_switches = {
                    "voluntary": voluntary_end - voluntary_start,
                    "involuntary": involuntary_end - involuntary_start,
                    "total": voluntary_end
                    - voluntary_start
                    + involuntary_end
                    - involuntary_start,
                }
        schedstat = None
        if groups["schedstat"]:
            row = groups["schedstat"][0]
            if len(row) != 7:
                raise ValueError("invalid schedstat metadata")
            values = list(map(int, row[1:]))
            if min(values) >= 0:
                if any(
                    end < begin
                    for begin, end in zip(values[:3], values[3:], strict=True)
                ):
                    raise ValueError("schedstat counter decreased")
                schedstat = {
                    "runtime_ns": values[3] - values[0],
                    "runnable_ns": values[4] - values[1],
                    "timeslices": values[5] - values[2],
                }
        if trace_text is not None:
            if (
                pid_ns != os.stat("/proc/self/ns/pid").st_ino
                or time_ns != os.stat("/proc/self/ns/time").st_ino
            ):
                raise ValueError("producer and analyzer namespaces differ")
            capture_start = int(groups["start"][0][1])
            capture_finish = int(groups["finish"][0][3])
            trace_events = parse_trace(
                trace_text, pid, tid, meta[3], capture_start, capture_finish
            )
            if trace_metadata is not None and (
                trace_metadata.get("lost_records") != 0
                or trace_metadata.get("cpu_coverage_complete") is not True
            ):
                raise ValueError("trace loss or incomplete CPU coverage")
            scheduler_totals = integrate_thread(
                trace_events, capture_start, capture_finish
            )
            thread_cpu_ns = checked(int(meta[15]) - int(meta[14]))
            scheduler_totals["thread_cpu_ns"] = thread_cpu_ns
            scheduler_totals["thread_cpu_clock_check"] = cpu_clock_crosscheck(
                scheduler_totals["running_ns"], thread_cpu_ns
            )
            if schedstat is not None:
                scheduler_totals["schedstat_crosscheck"] = {
                    "schedstat_runtime_ns": schedstat["runtime_ns"],
                    "runtime_minus_trace_running_ns": (
                        schedstat["runtime_ns"] - scheduler_totals["running_ns"]
                    ),
                    "schedstat_runnable_ns": schedstat["runnable_ns"],
                    "schedstat_minus_trace_runnable_ns": (
                        schedstat["runnable_ns"] - scheduler_totals["runnable_ns"]
                    ),
                    "schedstat_timeslices": schedstat["timeslices"],
                }
            trace_status = "SUPPORTED"
            for item, values in zip(offers, parsed, strict=False):
                if not item["attempted"]:
                    continue
                (
                    _,
                    _,
                    begin,
                    _,
                    _,
                    _,
                    _,
                    target,
                    wait,
                    submit_lo,
                    _,
                    submit_hi,
                    _,
                    _,
                    _,
                    _,
                ) = values[:16]
                attrib = attribute_wait(trace_events, begin, target, wait, submit_lo)
                item["scheduler"] = attrib
                if attrib is None:
                    trace_status = "INCONCLUSIVE"
                elif not attrib["preempted"]:
                    (
                        _,
                        planned,
                        _,
                        _,
                        mono_lo,
                        steady_sample,
                        mono_hi,
                        target_steady,
                        wait_return,
                        stamp_lo,
                        legacy,
                        stamp_hi,
                        _,
                        _,
                        _,
                        _,
                    ) = values[:16]
                    target_interval = clock_interval(
                        mono_lo, steady_sample, mono_hi, target_steady
                    )
                    deadline_interval = interval_sub(
                        target_interval, (planned, planned)
                    )
                    timer_delay = interval_sub(
                        (attrib["wakeup_ns"], attrib["wakeup_ns"]), target_interval
                    )
                    target_shift = interval_sub(target_interval, deadline_interval)
                    runnable = (
                        attrib["runnable_delay_ns"],
                        attrib["runnable_delay_ns"],
                    )
                    after_run = (wait_return - attrib["switch_in_ns"],) * 2
                    after_wait = interval_sub(
                        (stamp_lo, stamp_hi), (wait_return, wait_return)
                    )
                    submit_deadline = interval_sub(
                        (stamp_lo, stamp_hi), deadline_interval
                    )
                    known = interval_add(
                        interval_add(timer_delay, target_shift),
                        interval_add(runnable, interval_add(after_run, after_wait)),
                    )
                    item["decomposition_ns"] = {
                        "timer_delivery": list(timer_delay),
                        "target_minus_planned": list(target_shift),
                        "runnable": list(runnable),
                        "wait_return_after_switch_in": list(after_run),
                        "submit_after_wait_return": list(after_wait),
                        "submit_minus_planned": list(submit_deadline),
                        "residual": list(interval_sub(submit_deadline, known)),
                    }
        return {
            "status": "analyzed" if trace_events is not None else "userspace-only",
            "trace_status": trace_status,
            "pid": pid,
            "tid": tid,
            "boot_id": meta[3],
            "pid_namespace": pid_ns,
            "time_namespace": time_ns,
            "process_start_ticks": process_start,
            "fixture_hash": meta[8],
            "pacing_arm": meta[17] if len(meta) == 19 else "sleep-until",
            "spin_window_ns": int(meta[18]) if len(meta) == 19 else 0,
            "window_ns": window,
            "steady_to_monotonic_offset_ns": [lower, upper],
            "scheduler_totals": scheduler_totals if trace_text is not None else None,
            "trace_metadata": trace_metadata,
            "producer_thread_cpu_ns": producer_cpu_ns,
            "producer_context_switches": producer_context_switches,
            "schedstat": schedstat,
            "unattempted": sum(not item["attempted"] for item in offers),
            "offers": offers,
        }
    except (IndexError, OverflowError) as error:
        raise ValueError("incomplete diagnostic record") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", help="diagnostic CSV from stderr")
    parser.add_argument("--trace", help="raw perf.data scheduler trace")
    args = parser.parse_args()
    try:
        with open(args.capture, newline="", encoding="utf-8") as source:
            trace_text, trace_metadata = (
                perf_events(args.trace) if args.trace else (None, None)
            )
            result = analyze(list(csv.reader(source)), trace_text, trace_metadata)
    except (OSError, ValueError) as error:
        print(f"invalid producer diagnostic: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
