"""Compare verified counter layouts or operation-state slot counts."""

import argparse
from fractions import Fraction
import os
from pathlib import Path
import signal
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
    decode_json,
    digest,
    file_digest,
    interrupt,
    launch,
    measurement_lock,
    read_pinned,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric
from hardware import discover
from profiling import native_command, read_native_capture

LAYOUTS = {"counter-shared", "counter-packed", "counter-padded"}
COUNTER = "atomic-counter"
OPERATION = "static-operation-state"


class Unsupported(ValueError):
    pass


def validate_design(design, permitted):
    if type(design["schema_version"]) is not int or design["schema_version"] != 1:
        raise ValueError("invalid counter design version")
    benchmark = design.get("benchmark", COUNTER)
    if benchmark not in (COUNTER, OPERATION):
        raise ValueError("unknown contention benchmark")
    fixed, candidate = design["fixed"], design["candidate"]
    if benchmark == COUNTER:
        if fixed not in LAYOUTS or candidate not in LAYOUTS or fixed == candidate:
            raise ValueError("declare two distinct counter layouts")
    elif (
        any(
            type(slots) is not int or not 1 <= slots <= 32
            for slots in (fixed, candidate)
        )
        or fixed == candidate
    ):
        raise ValueError("declare two distinct bounded slot counts")
    cpus = design["cpus"]
    if (
        not isinstance(cpus, list)
        or not 2 <= len(cpus) <= 32
        or any(type(cpu) is not int or cpu not in permitted for cpu in cpus)
        or len(set(cpus)) != len(cpus)
    ):
        raise ValueError(
            "contention comparison requires distinct permitted logical CPUs"
        )
    count, repeats = work_per_thread(design), design["repetitions"]
    if (
        type(count) is not int
        or not 1 <= count <= min(1_000_000, 4_000_000 // len(cpus))
        or type(repeats) is not int
        or not 6 <= repeats <= 32
        or repeats % 2
    ):
        raise ValueError("invalid operation count or counterbalanced repetition count")


def work_per_thread(design):
    return design[
        (
            "operations_per_worker"
            if design.get("benchmark") == OPERATION
            else "updates_per_worker"
        )
    ]


def validate_capture(row, design, arm_value):
    cpus = design["cpus"]
    benchmark = design.get("benchmark", COUNTER)
    expected = {
        "schema_version": 1,
        "benchmark": benchmark,
        "slots" if benchmark == OPERATION else "layout": arm_value,
        "workers": len(cpus),
        "completed": len(cpus) * work_per_thread(design),
    }
    for key, value in expected.items():
        if type(row.get(key)) is not type(value) or row[key] != value:
            raise ValueError(f"contention capture differs from frozen {key}")
    places = row["thread_placement"]
    if len(places) != len(cpus) or any(
        place["affinity_verified"] is not True
        or place["initial_cpu"] != cpu
        or place["final_cpu"] != cpu
        or place["observed_migrations"] != 0
        for place, cpu in zip(places, cpus)
    ):
        raise ValueError("contention placement differs from frozen CPU list")
    for key in ("wall_ns", "process_cpu_ns"):
        if type(row[key]) is not int or row[key] <= 0:
            raise ValueError(f"contention capture has no resolved {key}")
    if benchmark == OPERATION:
        busy = row["busy_by_worker"]
        if (
            type(row["backing_bytes_per_slot"]) is not int
            or row["backing_bytes_per_slot"] <= 0
            or not isinstance(busy, list)
            or len(busy) != len(cpus)
            or any(type(value) is not int or value < 0 for value in busy)
            or (arm_value >= len(cpus) and any(busy))
        ):
            raise ValueError("invalid static operation reservation accounting")
        return
    layout = arm_value
    stride, line = row["counter_stride_bytes"], row["cache_line_bytes"]
    if (
        type(stride) is not int
        or (layout == "counter-shared" and stride != 0)
        or (
            layout != "counter-shared"
            and (
                type(line) is not int
                or line < 1
                or stride < 1
                or (layout == "counter-packed" and stride >= line)
                or (layout == "counter-padded" and stride != line)
            )
        )
    ):
        raise ValueError("counter layout does not match the recorded cache line size")


def evaluate(pairs, *, benchmark=COUNTER):
    rates, cpu_costs = [], []
    for left, right in pairs:
        geometry = (
            "backing_bytes_per_slot" if benchmark == OPERATION else "cache_line_bytes"
        )
        if left.get(geometry) != right.get(geometry):
            raise ValueError(f"contention geometry changed within pair: {geometry}")
        rates.append(
            tuple(Fraction(row["completed"], row["wall_ns"]) for row in (left, right))
        )
        cpu_costs.append(
            tuple(
                Fraction(row["process_cpu_ns"], row["completed"])
                for row in (left, right)
            )
        )
    unit = "operation" if benchmark == OPERATION else "update"
    metrics = {
        f"{unit}_throughput": compare_metric("throughput", rates),
        f"process_cpu_per_{unit}": compare_metric("cpu_seconds_per_on_time", cpu_costs),
    }
    statuses = {row["status"] for row in metrics.values()}
    return {
        "status": (
            "FAIL"
            if "fail" in statuses
            else "PASS" if statuses == {"pass"} else "INCONCLUSIVE"
        ),
        "comparisons": metrics,
    }


def capture(args, design, role, stem, evidence, *, diagnostic=False):
    path = args.out / (stem + ".json")
    stderr = args.out / (stem + ".stderr")
    binary = bind(args.binary, design["binary_sha256"])
    benchmark = design.get("benchmark", COUNTER)
    workers = str(len(design["cpus"]))
    command = (
        ["operation-state", workers, str(design[role])]
        if benchmark == OPERATION
        else [design[role], workers]
    )
    argv = [
        str(binary),
        *command,
        str(work_per_thread(design)),
        "--cpus",
        ",".join(map(str, design["cpus"])),
    ]
    counters = None
    if diagnostic:
        profiler = bind(args.profiler, args.profiler_sha256)
        counters = args.out / (stem + ".counters.json")
        argv = native_command(profiler, counters, argv)
    entry = {
        "capture": path.name,
        "stderr": stderr.name,
        "argv": argv,
        "status": "INVALID",
        "instrumentation": "native-process-tree" if diagnostic else "off",
    }
    evidence["captures"].append(entry)
    try:
        if stable_environment() != evidence["environment"]:
            raise ValueError("effective environment changed before capture")
        code = launch(argv, path, stderr, 20)
        entry["exit_code"] = code
        if code == 77:
            entry["status"] = "UNSUPPORTED"
            raise Unsupported(stderr.read_text(errors="replace").strip())
        if code != 0:
            raise ValueError(f"{stem} exited {code}")
        if stable_environment() != evidence["environment"]:
            raise ValueError("effective environment changed during capture")
        bind(binary, design["binary_sha256"])
        row = decode_json(path.read_bytes())
        validate_capture(row, design, design[role])
        if counters:
            bind(profiler, args.profiler_sha256)
            profile = read_native_capture(counters, useful_work=row["completed"])
            entry["hardware_counters"] = profile
            if (
                profile.get("status") == "invalid"
                or profile.get("workload_exit") != code
            ):
                raise ValueError(f"{stem} missing or invalid native counter report")
            entry["workload_status"] = "PASS"
            entry["status"] = (
                "PASS" if profile["status"] == "available" else "UNSUPPORTED"
            )
            return row
        entry["status"] = "PASS"
        return row
    finally:
        if path.exists():
            entry["capture_sha256"] = file_digest(path)
        if stderr.exists():
            entry["stderr_sha256"] = file_digest(stderr)
        if counters and counters.exists():
            entry["counter_artifact"] = {
                "path": counters.name,
                "sha256": file_digest(counters),
            }


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        raw = read_pinned(args.design, args.design_sha256)
        design = decode_json(raw)
        validate_design(design, os.sched_getaffinity(0))
        evidence.update(
            lock=lock, design_sha256=digest(raw), environment=stable_environment()
        )
        (args.out / "design.json").write_bytes(raw)
        write_json(args.out / "hardware.json", discover())
        evidence["hardware_sha256"] = file_digest(args.out / "hardware.json")
        orders = (("fixed", "candidate"), ("candidate", "fixed"))
        frozen = {
            "orders": orders,
            "thresholds": {
                metric: str(GUARDRAILS[metric][1])
                for metric in ("throughput", "cpu_seconds_per_on_time")
            },
        }
        write_json(args.out / "frozen.json", frozen)
        evidence["frozen_sha256"] = file_digest(args.out / "frozen.json")
        benchmark = design.get("benchmark", COUNTER)
        qualified = [
            capture(args, design, role, f"qualification-{role}", evidence)
            for role in orders[0]
        ]
        geometry = (
            "backing_bytes_per_slot" if benchmark == OPERATION else "cache_line_bytes"
        )
        if qualified[0][geometry] != qualified[1][geometry]:
            raise ValueError(
                f"contention geometry changed during qualification: {geometry}"
            )
        evidence["qualification"] = {"status": "PASS"}
        if args.mode == "qualification":
            return
        if args.mode == "diagnostic":
            evidence["profiler_sha256"] = args.profiler_sha256
            profiled = [
                capture(
                    args, design, role, f"diagnostic-{role}", evidence, diagnostic=True
                )
                for role in orders[0]
            ]
            if any(
                row[geometry] != reference[geometry]
                for row, reference in zip(profiled, qualified)
            ):
                raise ValueError(
                    f"contention geometry changed during diagnosis: {geometry}"
                )
            if any(
                entry["status"] == "UNSUPPORTED" for entry in evidence["captures"][-2:]
            ):
                raise Unsupported(
                    "native counters unavailable in one or both diagnostic arms"
                )
            return
        pairs = []
        for slot in range(design["repetitions"]):
            arms = {
                role: capture(args, design, role, f"pair-{slot:02}-{role}", evidence)
                for role in orders[slot % len(orders)]
            }
            pairs.append((arms["fixed"], arms["candidate"]))
        evidence["statistical_evaluation"] = evaluate(pairs, benchmark=benchmark)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement", "diagnostic"), required=True
    )
    parser.add_argument("--profiler", type=Path)
    parser.add_argument("--profiler-sha256")
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    args = parser.parse_args()
    if not args.lock.is_absolute():
        parser.error("measurement lock path must be absolute")
    if args.mode == "diagnostic":
        if not (args.profiler and args.profiler_sha256):
            parser.error("diagnostic mode requires a pinned native profiler")
    elif args.profiler or args.profiler_sha256:
        parser.error("native counters are available only in diagnostic mode")
    args.out.mkdir()
    signal.signal(signal.SIGTERM, interrupt)
    evidence = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "captures": [],
        "qualification": {"status": "NOT_RUN"},
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        execute(args, evidence)
        evidence["status"] = "PASS"
    except Unsupported as error:
        evidence.update(status="UNSUPPORTED", reason=str(error))
    except BlockingIOError:
        evidence.update(status="NOT_RUN", reason="host measurement lock busy")
    except (
        OSError,
        KeyError,
        TypeError,
        ValueError,
        subprocess.SubprocessError,
        KeyboardInterrupt,
    ) as error:
        evidence.update(status="INVALID", reason=str(error) or "interrupted")
    finally:
        write_json(args.out / "evidence.json", evidence, default=float)
    if evidence["status"] != "PASS":
        return 2
    return {"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 3, "NOT_RUN": 0}[
        evidence["statistical_evaluation"]["status"]
    ]


if __name__ == "__main__":
    raise SystemExit(main())
