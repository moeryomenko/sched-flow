"""Qualify and compare equivalent raw storage profiles on a local scratch filesystem."""

import argparse
from fractions import Fraction
import hashlib
import os
from pathlib import Path
import signal
import stat
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
    decode_json,
    file_digest,
    interrupt,
    launch,
    measurement_lock,
    read_pinned,
    resource_snapshot,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric
from profiling import parse_native_capture


PROFILES = {
    "ordinary": (),
    "registered": ("--fixed-files", "--fixed-buffers"),
    "sqpoll": ("--sqpoll",),
    "iopoll": ("--iopoll",),
}
ARMS = ("fixed", "candidate")


def order_hash(count, seed):
    order = list(range(count))
    for cursor in range(count, 1, -1):
        seed = (seed * 1664525 + 1013904223) % 2**32
        other = seed % cursor
        order[cursor - 1], order[other] = order[other], order[cursor - 1]
    value = 14695981039346656037
    for index in order:
        value = ((value ^ index) * 1099511628211) % 2**64
    return value


def validate_design(design):
    if (
        set(design)
        != {
            "schema_version",
            "binary_sha256",
            "io",
            "direction",
            "block_bytes",
            "queue_depth",
            "operations",
            "seed",
            "repetitions",
            "fixed",
            "candidate",
        }
        or type(design["schema_version"]) is not int
        or design["schema_version"] != 1
    ):
        raise ValueError("invalid storage design schema")
    block, depth, count, seed, repetitions = (
        design[key]
        for key in ("block_bytes", "queue_depth", "operations", "seed", "repetitions")
    )
    if any(
        type(value) is not int for value in (block, depth, count, seed, repetitions)
    ):
        raise ValueError("storage geometry must use integers")
    if (
        block not in (4096, 16384, 65536, 1048576)
        or not 1 <= depth <= 128
        or not 16 <= count <= 65536
        or block * count > 2**30
        or not 6 <= repetitions <= 32
        or repetitions % 2
        or not 0 <= seed < 2**32 - repetitions
        or design["io"] not in ("buffered", "direct")
        or design["direction"] not in ("read", "write", "mixed")
        or any(design[name] not in PROFILES for name in ARMS)
        or design["fixed"] == design["candidate"]
        or (
            "iopoll" in (design["fixed"], design["candidate"])
            and design["io"] != "direct"
        )
    ):
        raise ValueError("unsupported storage design geometry or contrast")
    schedules = [order_hash(count, seed + offset) for offset in range(repetitions + 1)]
    if len(set(schedules)) != len(schedules):
        raise ValueError("qualification and evaluation reuse an effective access order")
    return schedules


def validate_capture(row, design, seed, schedule, profile, device, *, diagnostic=False):
    count, direction = design["operations"], design["direction"]
    writes = 0 if direction == "read" else count if direction == "write" else count // 2
    expected = {
        "schema_version": 1,
        "backend": "raw-liburing",
        "device": device,
        "completed_reads": count - writes,
        "completed_writes": writes,
        "completed_bytes": count * design["block_bytes"],
        "block_bytes": design["block_bytes"],
        "queue_depth": design["queue_depth"],
        "seed": seed,
        "order_hash_u64": schedule,
        "direct": design["io"] == "direct",
        "random": True,
        "fixed_buffers": profile == "registered",
        "fixed_files": profile == "registered",
        "ring_mode": profile if profile in ("iopoll", "sqpoll") else "ordinary",
        "completion_batch_limit": 1,
    }
    for key, value in expected.items():
        if type(row.get(key)) is not type(value) or row[key] != value:
            raise ValueError(f"capture does not match planned {key}")
    if (
        (("phase_counters" in row) != diagnostic or "cancellation" in row)
        or type(row.get("wall_ns")) is not int
        or row["wall_ns"] <= 0
        or type(row.get("submit_reap_thread_cpu_ns")) is not int
        or row["submit_reap_thread_cpu_ns"] < 0
    ):
        raise ValueError("capture contains diagnostics or lacks timing")
    return Fraction(row["completed_bytes"], row["wall_ns"])


def run_arm(args, design, device, destination, attempts, offset, schedule, arm):
    diagnostic = args.mode == "diagnostic"
    phase = (
        "diagnostic"
        if diagnostic
        else "qualification" if offset == 0 else "measurement"
    )
    stem = f"{phase}-{offset:02}-{arm}"
    capture, stderr = (
        destination / f"{stem}.{suffix}" for suffix in ("json", "stderr")
    )
    seed = design["seed"] + offset
    argv = [
        str(bind(args.binary, design["binary_sha256"])),
        str(args.scratch),
        design["io"],
        "random",
        design["direction"],
        str(design["block_bytes"]),
        str(design["queue_depth"]),
        str(design["operations"]),
        "--seed",
        str(seed),
        *PROFILES[design[arm]],
    ]
    if diagnostic:
        argv.append("--phase-counters")
    entry = {
        "phase": phase,
        "pair": offset,
        "arm": arm,
        "seed": seed,
        "argv": argv,
        "status": "INVALID",
        "before": resource_snapshot(),
    }
    attempts.append(entry)
    try:
        exit_code = launch(argv, capture, stderr, 180)
        entry["exit_code"] = exit_code
        if exit_code == 77:
            entry.update(
                status="UNSUPPORTED", reason=stderr.read_text(errors="replace").strip()
            )
            return None
        if exit_code:
            raise ValueError(f"{phase} {arm} exited {exit_code}")
        raw = decode_json(capture.read_bytes())
        result = validate_capture(
            raw,
            design,
            seed,
            schedule,
            design[arm],
            device,
            diagnostic=diagnostic,
        )
        if diagnostic:
            if raw["phase_counters"]["wall_ns"] != raw["wall_ns"]:
                raise ValueError(
                    "storage counter scope does not match the timed windows"
                )
            counters = parse_native_capture(
                raw["phase_counters"],
                scope="storage-submit-reap-thread",
                useful_work=design["operations"],
            )
            if counters["status"] == "invalid":
                raise ValueError("invalid storage phase counters")
            for counter in counters["counters"]:
                if counter["status"] == "available":
                    counter["per_transferred_byte"] = (
                        counter["scaled"] / raw["completed_bytes"]
                    )
            entry["hardware_counters"] = counters
        entry["status"] = "PASS"
        return result
    finally:
        entry["after"] = resource_snapshot()
        for path in (capture, stderr):
            if path.exists():
                entry[path.suffix.lstrip(".")] = {
                    "path": path.name,
                    "sha256": file_digest(path),
                }


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        raw = read_pinned(args.design, args.design_sha256)
        design = decode_json(raw)
        schedules = validate_design(design)
        status = args.scratch.lstat()
        if not stat.S_ISDIR(status.st_mode):
            raise ValueError("scratch must be a real directory")
        device = f"{os.major(status.st_dev)}:{os.minor(status.st_dev)}"
        environment = stable_environment()
        (args.out / "design.json").write_bytes(raw)
        evidence.update(
            design_sha256=hashlib.sha256(raw).hexdigest(),
            binary_sha256=design["binary_sha256"],
            device=device,
            environment=environment,
            lock=lock,
            minimum_throughput_ratio=str(GUARDRAILS["throughput"][1]),
            order="fixed then candidate in odd slots; reversed in even slots",
        )
        pairs = []
        last = design["repetitions"] if args.mode == "measurement" else 0
        for offset in range(last + 1):
            order = ARMS if offset % 2 else ARMS[::-1]
            values = {}
            for arm in order:
                if (
                    stable_environment() != environment
                    or args.scratch.lstat().st_dev != status.st_dev
                ):
                    raise ValueError("execution environment or scratch device changed")
                values[arm] = run_arm(
                    args,
                    design,
                    device,
                    args.out,
                    evidence["attempts"],
                    offset,
                    schedules[offset],
                    arm,
                )
                if stable_environment() != environment:
                    evidence["attempts"][-1]["status"] = "INVALID"
                    raise ValueError("execution environment changed during capture")
            if offset == 0:
                if args.mode != "diagnostic":
                    evidence["qualification"] = {
                        "status": (
                            "PASS" if None not in values.values() else "UNSUPPORTED"
                        )
                    }
                if None in values.values():
                    return "UNSUPPORTED"
            else:
                pairs.append(tuple(values[name] for name in ARMS))
        if args.mode == "measurement":
            result = compare_metric("throughput", pairs)
            evidence["statistical_evaluation"] = result | {
                "status": result["status"].upper(),
                "metric": "submit-reap-bytes-per-ns-ratio",
            }
        return "UNSUPPORTED" if any(None in pair for pair in pairs) else "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("scratch", type=Path)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement", "diagnostic"), required=True
    )
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    args = parser.parse_args()
    if not args.lock.is_absolute() or not args.scratch.is_absolute():
        parser.error("lock and dedicated scratch paths must be absolute")
    args.out.mkdir()
    signal.signal(signal.SIGTERM, interrupt)
    evidence = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "attempts": [],
        "qualification": {"status": "NOT_RUN"},
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        evidence["status"] = execute(args, evidence)
    except BlockingIOError:
        evidence.update(status="NOT_RUN", reason="host measurement lock busy")
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
        KeyboardInterrupt,
    ) as error:
        evidence.update(status="INVALID", reason=str(error) or "interrupted")
    finally:
        write_json(args.out / "evidence.json", evidence, default=float)
    return 0 if evidence["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
