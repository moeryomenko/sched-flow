"""Capture and attribute the saturated SMT diagnostic using Linux scheduler events."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

from saturated_audit import audit, read_rows
from scheduler_join import join
from scheduler_trace import EVENTS, LINE, scheduler_record_command

BENCHMARKS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(BENCHMARKS), str(BENCHMARKS / "paired-score")]
from hardware import discover
from profiling import recorded_events, recording_failure, resource_snapshot
from research import (
    bind,
    file_digest,
    launch,
    measurement_lock,
    stable_environment,
    write_json,
)

MAX_ARTIFACT_BYTES = 64 * 1024**2


def record(args, report):
    binary = bind(args.binary, args.binary_sha256)
    hardware = discover()
    write_json(args.out / "hardware.json", hardware)
    scope = hardware["cpu_scope"]
    cpus = scope["effective_cpus"].get("value")
    if not cpus or cpus != scope["online_cpus"].get("value"):
        report.update(
            status="UNSUPPORTED", reason="complete-online-cpu-trace-scope-unavailable"
        )
        return
    if not args.common_namespace:
        report.update(
            status="UNSUPPORTED", reason="common-pid-and-time-namespace-unverified"
        )
        return
    trace, runtime, log = (
        args.out / name
        for name in ("sched.data", "runtime.jsonl", "perf-record.stderr")
    )
    argv = [
        str(binary),
        "1",
        "fixed2",
        "50",
        "1",
        "1",
        "1024",
        "mixed",
        "16",
        "29",
        "1000",
        "0",
        "successor-mixed-tid-v1",
    ]
    command = scheduler_record_command(trace, cpus, argv)
    environment = stable_environment()
    report.update(
        argv=command,
        before=resource_snapshot(),
        hardware_sha256=file_digest(args.out / "hardware.json"),
        namespaces={
            name: os.readlink(f"/proc/self/ns/{name}") for name in ("pid", "time")
        },
    )
    code = launch(command, runtime, log, 20)
    report.update(after=resource_snapshot(), exit_code=code)
    if code:
        reason = recording_failure(log.read_text())
        report.update(
            status="NOT_RUN" if reason == "permission-denied" else "INVALID",
            reason=reason,
        )
        return
    if stable_environment() != environment:
        raise ValueError("effective environment changed during scheduler capture")
    retained = recorded_events(trace)
    if retained is None or not set(EVENTS) <= retained:
        raise ValueError("scheduler capture did not retain all requested tracepoints")
    if (
        not 0 < trace.stat().st_size <= MAX_ARTIFACT_BYTES
        or runtime.stat().st_size > MAX_ARTIFACT_BYTES
    ):
        raise ValueError("scheduler capture does not fit archive bounds")
    bind(binary, args.binary_sha256)
    perf = shutil.which("perf") or "perf"
    script_args = [
        perf,
        "script",
        "-i",
        str(trace),
        "--ns",
        "--show-lost-events",
        "-F",
        "time,event,trace",
    ]
    transcript, diagnostics = (
        args.out / name for name in ("sched-script.txt", "perf-script.stderr")
    )
    code = launch(script_args, transcript, diagnostics, 15)
    if (
        code
        or diagnostics.stat().st_size
        or transcript.stat().st_size > MAX_ARTIFACT_BYTES
    ):
        raise ValueError("scheduler trace decode failed or emitted diagnostics")
    text = transcript.read_text().splitlines()
    timestamps = [
        int(row["seconds"]) * 10**9 + int(row["nanos"])
        for line in text
        if (row := LINE.fullmatch(line.strip()))
    ]
    if not timestamps:
        raise ValueError("scheduler trace has no observations")
    records = list(read_rows(runtime.read_text().splitlines()))
    audit(records)
    receipts = [row for row in records[1:] if row["type"] == "task" and row["valid"]]
    result = join(
        records[0],
        receipts,
        text,
        trace_start_ns=min(timestamps),
        trace_end_ns=max(timestamps),
        lost_records=0,
        namespace="common-pid-and-monotonic",
    )
    write_json(args.out / "latency.json", result)
    report.update(
        status="PASS",
        latency_sha256=file_digest(args.out / "latency.json"),
        raw_trace_sha256=file_digest(trace),
        runtime_sha256=file_digest(runtime),
        transcript_sha256=file_digest(transcript),
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--common-namespace",
        action="store_true",
        help="assert perf tracepoint task IDs and workload share PID and time namespace",
    )
    args = parser.parse_args()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "diagnostic",
        "binary_sha256": args.binary_sha256,
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            record(args, report)
    except BlockingIOError:
        report.update(status="NOT_RUN", reason="host-lock-busy")
    except (
        OSError,
        KeyError,
        TypeError,
        ValueError,
        subprocess.SubprocessError,
    ) as error:
        report.update(status="INVALID", reason=str(error))
    finally:
        write_json(args.out / "evidence.json", report)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
