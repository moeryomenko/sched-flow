"""Run concurrent bounded TCP replays on independent private loopback endpoints."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
from pathlib import Path
import signal
import subprocess
import sys
import time

from replay import replay, validate_ledger

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
    decode_json,
    digest,
    file_digest,
    interrupt,
    measurement_lock,
    read_pinned,
    resource_snapshot,
    stable_environment,
    write_json,
)


def summarize(results, origin, window_ns):
    rates, starts, ends = [], [], []
    offered = on_time = delivered = useful_bytes = 0
    workers = []
    for result in results:
        summary = result["summary"]
        offered += summary["offered"]
        on_time += summary["on_time"]
        delivered += summary["completed"]
        final = summary["completed"] * result["frame_bytes"]
        useful_bytes += final
        rates.append(summary["on_time"] / summary["offered"])
        attempts = [
            row["attempt_ns"] for row in result["offers"] if "attempt_ns" in row
        ]
        last = [
            row["delivery_ns"]
            for row in result["offers"]
            if 0 <= row.get("delivery_ns", window_ns + 1) <= window_ns
        ]
        if attempts and last:
            starts.append(min(attempts))
            ends.append(max(last))
        workers.append(
            {
                "cpu": result["cpu"],
                "offered": summary["offered"],
                "completed": summary["completed"],
                "on_time": summary["on_time"],
                "late_or_missing": summary["offered"] - summary["on_time"],
                "completed_bytes": final,
                "deadline_failures": summary.get("deadline_failures", 0),
                "deadlines_due": summary.get("due", 0),
            }
        )
    denominator = len(rates) * sum(rate * rate for rate in rates)
    return {
        "scheduled_monotonic_origin_ns": origin,
        "window_ns": window_ns,
        "workers": workers,
        "offered": offered,
        "completed": delivered,
        "on_time": on_time,
        "bytes_per_second_at_cutoff": useful_bytes * 1e9 / window_ns,
        "jain_on_time_demand_satisfaction": (
            sum(rates) ** 2 / denominator if denominator else None
        ),
        "all_connection_active_envelope_overlap_ns": (
            max(0, min(ends) - max(starts)) if len(starts) == len(workers) else 0
        ),
    }


def execute(args, evidence, *, held_lock=None):
    with (
        measurement_lock(args.lock) if held_lock is None else nullcontext(held_lock)
    ) as lock:
        raw = read_pinned(args.design, args.design_sha256)
        design = decode_json(raw)
        if (
            type(design["schema_version"]) is not int
            or design["schema_version"] != 1
            or design["backend"] not in ("one-shot", "multishot")
            or design["frame_bytes"] not in (64, 16384)
            or not 1 <= len(design["connections"]) <= 8
        ):
            raise ValueError("invalid TCP cohort design")
        directory = args.design.resolve().parent
        binary = bind(args.binary, design["binary_sha256"])
        profiler = (
            bind(args.profiler, design["profiler_sha256"])
            if args.profiler is not None
            else None
        )
        environment = stable_environment()
        affinity = environment["cpu_scope"]["effective_cpus"]["value"]
        inputs, seeds, windows = [], set(), set()
        for connection in design["connections"]:
            cpu = connection["cpu"]
            if type(cpu) is not int or cpu not in affinity:
                raise ValueError("connection CPU is outside effective placement")
            ledger_raw = read_pinned(
                directory / connection["ledger"], connection["sha256"]
            )
            ledger = decode_json(ledger_raw)
            validate_ledger(ledger)
            if ledger["kind"] != "tcp" or ledger["seed"] % 256 in seeds:
                raise ValueError(
                    "TCP connections require disjoint effective ledger seeds"
                )
            seeds.add(ledger["seed"] % 256)
            windows.add(ledger["window_ns"])
            inputs.append((ledger_raw, cpu))
        if len(windows) != 1:
            raise ValueError("TCP connections must share an observation window")
        window = windows.pop()
        (args.out / "design.json").write_bytes(raw)
        evidence.update(
            design_sha256=digest(raw),
            binary_sha256=design["binary_sha256"],
            environment=environment,
            lock=lock,
            before=resource_snapshot(),
        )
        if profiler is not None:
            evidence["profiler_sha256"] = design["profiler_sha256"]
        for index, (ledger, _) in enumerate(inputs):
            (args.out / f"ledger-{index:02}.json").write_bytes(ledger)
        origin = time.monotonic_ns() + 500_000_000
        with ThreadPoolExecutor(max_workers=len(inputs)) as pool:
            counters = [
                args.out / f"capture-{i:02}.counters.json" for i in range(len(inputs))
            ]
            futures = [
                pool.submit(
                    replay,
                    ledger,
                    binary,
                    design["backend"],
                    cpu,
                    research_frame_bytes=design["frame_bytes"],
                    research_start_ns=origin,
                    receive_pause_ns=design.get("receive_pause_ns"),
                    native_profiler=profiler,
                    counter_output=counters[index] if profiler is not None else None,
                )
                for index, (ledger, cpu) in enumerate(inputs)
            ]
            for index, future in enumerate(futures):
                entry = {"connection": index, "status": "INVALID"}
                evidence["captures"].append(entry)
                try:
                    result = future.result()
                    path = args.out / f"capture-{index:02}.json"
                    write_json(path, result)
                    entry.update(path=path.name, sha256=file_digest(path))
                    if result["fallback"]:
                        entry.update(
                            status="UNSUPPORTED", reason="requested backend fell back"
                        )
                    elif result["verified_frames"] == 0:
                        entry["reason"] = "connection did no verified work"
                    elif (
                        profiler is not None
                        and result["hardware_counters"]["status"] == "invalid"
                    ):
                        entry["reason"] = "invalid native profiling artifact"
                    else:
                        entry["status"] = "PASS"
                except (
                    OSError,
                    ValueError,
                    KeyError,
                    TypeError,
                    subprocess.SubprocessError,
                ) as error:
                    entry["reason"] = str(error)
                finally:
                    if profiler is not None and counters[index].exists():
                        entry["counter_artifact"] = {
                            "path": counters[index].name,
                            "sha256": file_digest(counters[index]),
                        }
        evidence["after"] = resource_snapshot()
        bind(binary, design["binary_sha256"])
        if profiler is not None:
            bind(profiler, design["profiler_sha256"])
        if stable_environment() != environment:
            raise ValueError("execution environment drifted")
        statuses = {row["status"] for row in evidence["captures"]}
        if "INVALID" in statuses:
            return "INVALID"
        if "UNSUPPORTED" in statuses:
            return "UNSUPPORTED"
        results = [
            decode_json((args.out / row["path"]).read_bytes())
            for row in evidence["captures"]
        ]
        evidence["cohort"] = summarize(results, origin, window)
        if (
            len(results) > 1
            and not evidence["cohort"]["all_connection_active_envelope_overlap_ns"]
        ):
            evidence["reason"] = "no common observed connection activity envelope"
            return "INCONCLUSIVE"
        return "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument("--profiler", type=Path)
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    args = parser.parse_args()
    if not args.lock.is_absolute():
        parser.error("measurement lock path must be absolute")
    args.out.mkdir()
    signal.signal(signal.SIGTERM, interrupt)
    evidence = {
        "schema_version": 1,
        "execution_mode": "diagnostic" if args.profiler else "qualification",
        "scope": "independent-ipv4-loopback-listeners",
        "captures": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        evidence["status"] = execute(args, evidence)
    except BlockingIOError:
        evidence.update(status="NOT_RUN", reason="host measurement lock busy")
    except (OSError, KeyError, TypeError, ValueError, KeyboardInterrupt) as error:
        evidence.update(status="INVALID", reason=str(error) or "interrupted")
    finally:
        write_json(args.out / "evidence.json", evidence)
    return 0 if evidence["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
