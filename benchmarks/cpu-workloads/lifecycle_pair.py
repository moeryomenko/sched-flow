"""Compare verified lifecycle batches using calibrated, frozen work."""

import argparse
from fractions import Fraction
from itertools import permutations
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
    resource_snapshot,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric
from profiling import (
    native_command,
    read_native_capture,
    record_command,
    recorded_events,
    record_event_results,
    recording_failure,
)


WORKLOADS = {
    "affine-f32": ("calibrate-affine", "affine-direct", ("affine-ts", "affine-ves")),
    "scalar-recurrence": (
        "calibrate",
        "direct",
        (
            "inline",
            "caller",
            "cross-thread",
            "managed-ts",
            "managed-ves",
            "dependency-chain",
            "fan-in",
            "bulk",
        ),
    ),
}


def validate_design(design):
    if (
        type(design["schema_version"]) is not int
        or design["schema_version"] != 1
        or design["workload"] not in WORKLOADS
    ):
        raise ValueError("invalid lifecycle design schema or workload")
    workload = WORKLOADS[design["workload"]]
    if design["fixed"] == design["candidate"] or any(
        design[role] not in workload[2] for role in ("fixed", "candidate")
    ):
        raise ValueError(
            "lifecycle arms must use the same workload with distinct paths"
        )
    count, target, repeats, seed = (
        design[key]
        for key in ("count", "target_ns", "repetitions", "qualification_seed")
    )
    if any(type(value) is not int for value in (count, target, repeats, seed)) or not (
        1 <= count <= 10_000_000
        and 0 <= target <= 1_000_000
        and 6 <= repeats <= 30
        and repeats % 6 == 0
        and 1 <= seed
        and seed + repeats < 1024
        and (target or design["workload"] == "scalar-recurrence")
    ):
        raise ValueError("invalid lifecycle geometry, target or independent seed range")
    if "cpu" in design and (type(design["cpu"]) is not int or design["cpu"] < 0):
        raise ValueError("invalid lifecycle CPU")
    return workload


def validate_batch(row, path, design, steps, seed):
    expected = {
        "schema_version": 1,
        "mode": "measurement",
        "path": path,
        "workload": design["workload"],
        "completed_operations": design["count"],
        "stopped_operations": 0,
        "iterations": steps,
        "seed": seed,
    }
    for key, value in expected.items():
        if type(row.get(key)) is not type(value) or row[key] != value:
            raise ValueError(f"lifecycle batch differs from planned {key}")
    for key in ("process_cpu_ns", "wall_ns", "checksum", "busy_retries"):
        if type(row[key]) is not int or row[key] < 0:
            raise ValueError(f"invalid lifecycle batch {key}")
    if not row["wall_ns"]:
        raise ValueError("wall clock did not resolve lifecycle batch")


def evaluate(pairs):
    throughput, cpu_cost, efficiency = [], [], []
    for pair in pairs:
        fixed, candidate, direct = (
            pair[arm] for arm in ("fixed", "candidate", "reference")
        )
        throughput.append(
            tuple(
                Fraction(row["completed_operations"], row["wall_ns"])
                for row in (fixed, candidate)
            )
        )
        cpu_cost.append(
            tuple(
                (
                    Fraction(row["process_cpu_ns"], row["completed_operations"])
                    if row["process_cpu_ns"]
                    else None
                )
                for row in (fixed, candidate)
            )
        )
        efficiency.append(
            {
                arm: (
                    Fraction(direct["process_cpu_ns"], row["process_cpu_ns"])
                    if direct["process_cpu_ns"] and row["process_cpu_ns"]
                    else None
                )
                for arm, row in (("fixed", fixed), ("candidate", candidate))
            }
        )
    reports = {
        "completion_throughput": compare_metric("throughput", throughput),
        "process_cpu_per_completion": compare_metric(
            "cpu_seconds_per_on_time", cpu_cost
        ),
    }
    statuses = {row["status"] for row in reports.values()}
    return {
        "status": (
            "FAIL"
            if "fail" in statuses
            else "PASS" if statuses == {"pass"} else "INCONCLUSIVE"
        ),
        "comparisons": reports,
        "scheduling_efficiency_proxy_by_pair": efficiency,
    }


def capture(args, design, stem, command, evidence, *, diagnostic=False):
    binary = bind(args.binary, design["binary_sha256"])
    stdout = args.out / (stem + ".json")
    stderr = args.out / (stem + ".stderr")
    entry = {
        "capture": stdout.name,
        "stderr": stderr.name,
        "argv": [str(binary), *map(str, command)],
        "status": "INVALID",
    }
    profile = None
    if diagnostic:
        if args.profiler:
            profile = args.out / (stem + ".counters.json")
            profiler = bind(args.profiler, args.profiler_sha256)
            entry["profiler_sha256"] = args.profiler_sha256
            entry["argv"] = native_command(profiler, profile, entry["argv"])
        else:
            profile = args.out / (stem + ".perf.data")
            entry["argv"] = record_command(profile, args.record_event, entry["argv"])
    evidence["captures"].append(entry)
    try:
        original_affinity = os.sched_getaffinity(0)
        cpu = evidence["placement"]["logical_cpu"]
        try:
            os.sched_setaffinity(0, {cpu})
            code = launch(
                entry["argv"], stdout, stderr, 180, env=os.environ | {"LC_ALL": "C"}
            )
        finally:
            os.sched_setaffinity(0, original_affinity)
        entry["exit_code"] = code
        if diagnostic and args.record_event:
            observed = (
                recorded_events(profile)
                if profile.exists() and profile.stat().st_size
                else None
            )
            diagnostics = stderr.read_text(errors="replace")
            entry["recording_events"] = record_event_results(
                args.record_event, observed, diagnostics
            )
            reason = recording_failure(diagnostics)
            if (
                code
                and not stdout.stat().st_size
                and not observed
                and (
                    reason != "recording-failed"
                    or "event syntax error" in diagnostics
                    or "unknown tracepoint" in diagnostics
                )
            ):
                entry.update(status="UNSUPPORTED", reason=reason)
                return entry, None
        if code == 77:
            entry.update(
                status="UNSUPPORTED", reason=stderr.read_text(errors="replace").strip()
            )
            return entry, None
        if code:
            raise ValueError(f"{stem} exited {code}")
        raw = decode_json(stdout.read_bytes())
        if raw.get("logical_cpu") != cpu or raw.get("final_logical_cpu") != cpu:
            raise ValueError(f"{stem} reported a CPU outside its frozen placement")
        if diagnostic and args.profiler:
            entry["hardware_counters"] = read_native_capture(
                profile,
                useful_work=(
                    design["count"] if design["workload"] == "affine-f32" else None
                ),
            )
            if entry["hardware_counters"]["status"] == "invalid":
                raise ValueError(f"{stem} missing or invalid hardware counter report")
        return entry, raw
    finally:
        for path in (stdout, stderr):
            if path.exists():
                entry[path.suffix.lstrip(".") + "_sha256"] = file_digest(path)
        if profile and profile.exists():
            entry["profile_artifact"] = profile.name
            entry["profile_sha256"] = file_digest(profile)


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        raw = read_pinned(args.design, args.design_sha256)
        design = decode_json(raw)
        calibration, reference, _ = validate_design(design)
        permitted = os.sched_getaffinity(0)
        cpu = design.get("cpu", min(permitted))
        if cpu not in permitted:
            raise ValueError("lifecycle CPU is outside effective affinity")
        environment = stable_environment()
        (args.out / "design.json").write_bytes(raw)
        evidence.update(
            lock=lock,
            design_sha256=digest(raw),
            binary_sha256=design["binary_sha256"],
            placement={"policy": "single-logical-cpu", "logical_cpu": cpu},
            environment=environment,
            before=resource_snapshot(),
        )
        if args.frozen:
            frozen_bytes = read_pinned(args.frozen, args.frozen_sha256)
            source = decode_json(frozen_bytes)
            if (
                source["design_sha256"] != evidence["design_sha256"]
                or source["placement"] != evidence["placement"]
            ):
                raise ValueError(
                    "frozen batch differs from diagnostic design or placement"
                )
            (args.out / "source-frozen.json").write_bytes(frozen_bytes)
            evidence["source_frozen_sha256"] = args.frozen_sha256
            steps = source["iterations"]
        else:
            entry, observed = capture(
                args,
                design,
                "calibration",
                (calibration, design["target_ns"]),
                evidence,
            )
            if observed is None:
                return "UNSUPPORTED"
            if (
                observed["mode"] != "calibration"
                or observed["target_ns"] != design["target_ns"]
                or observed["workload"] != design["workload"]
            ):
                raise ValueError("calibration does not match the frozen design")
            steps = observed["iterations"]
            entry["status"] = "PASS"
        if type(steps) is not int or not 0 <= steps <= 2**24:
            raise ValueError("invalid calibration work count")
        paths = {arm: design[arm] for arm in ("fixed", "candidate")} | {
            "reference": reference
        }
        order = list(permutations(paths))
        frozen = {
            "design_sha256": evidence["design_sha256"],
            "paths": paths,
            "placement": evidence["placement"],
            "iterations": steps,
            "count": design["count"],
            "balanced_order": order,
            "repetitions": design["repetitions"],
            "thresholds": {
                name: str(GUARDRAILS[name][1])
                for name in ("throughput", "cpu_seconds_per_on_time")
            },
        }
        write_json(args.out / "frozen.json", frozen)
        evidence["frozen_sha256"] = file_digest(args.out / "frozen.json")
        pairs = []
        last = design["repetitions"] if args.mode == "measurement" else 0
        for slot in range(last + 1):
            seed = design["qualification_seed"] + slot
            rows = {}
            phase = "qualification" if slot == 0 else "measurement"
            for arm in order[(slot - 1) % len(order)]:
                if stable_environment() != environment:
                    raise ValueError("lifecycle measurement environment drifted")
                entry, row = capture(
                    args,
                    design,
                    f"{phase}-{slot:02}-{arm}",
                    (paths[arm], design["count"], steps, "--seed", seed),
                    evidence,
                )
                if row is None:
                    return "UNSUPPORTED"
                if stable_environment() != environment:
                    raise ValueError("lifecycle measurement environment drifted")
                validate_batch(row, paths[arm], design, steps, seed)
                rows[arm] = row
                entry["status"] = "PASS"
            if len({row["checksum"] for row in rows.values()}) != 1:
                raise ValueError("matched arms did not perform equivalent useful work")
            if slot == 0:
                evidence["qualification"] = {"status": "PASS"}
            else:
                pairs.append(rows)
        if args.mode == "diagnostic":
            seed = design["qualification_seed"]
            checksum = rows["reference"]["checksum"]
            statuses = []
            for arm, path in paths.items():
                if stable_environment() != environment:
                    raise ValueError("lifecycle diagnostic environment drifted")
                entry, row = capture(
                    args,
                    design,
                    f"diagnostic-{arm}",
                    (path, design["count"], steps, "--seed", seed),
                    evidence,
                    diagnostic=True,
                )
                if stable_environment() != environment:
                    raise ValueError("lifecycle diagnostic environment drifted")
                if row is not None:
                    validate_batch(row, path, design, steps, seed)
                    if row["checksum"] != checksum:
                        raise ValueError("diagnostic work differs from qualification")
                    entry["workload_status"] = "PASS"
                    available = (
                        entry["hardware_counters"]["status"] == "available"
                        if args.profiler
                        else any(
                            event["status"] == "available"
                            for event in entry["recording_events"]
                        )
                    )
                    entry["status"] = "PASS" if available else "UNSUPPORTED"
                statuses.append(entry["status"])
            evidence["after"] = resource_snapshot()
            return "PASS" if set(statuses) == {"PASS"} else "UNSUPPORTED"
        if pairs:
            evidence["statistical_evaluation"] = evaluate(pairs)
        evidence["after"] = resource_snapshot()
        return "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement", "diagnostic"), required=True
    )
    profiler_options = parser.add_mutually_exclusive_group()
    profiler_options.add_argument("--profiler", type=Path)
    profiler_options.add_argument("--record-event", action="append")
    parser.add_argument("--profiler-sha256")
    parser.add_argument("--frozen", type=Path)
    parser.add_argument("--frozen-sha256")
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    args = parser.parse_args()
    if not args.lock.is_absolute():
        parser.error("measurement lock path must be absolute")
    if (args.mode == "diagnostic") != bool(args.profiler or args.record_event):
        parser.error("diagnostic mode requires a profiler or recording event")
    if bool(args.profiler) != bool(args.profiler_sha256):
        parser.error("--profiler and --profiler-sha256 must be supplied together")
    if bool(args.frozen) != bool(args.frozen_sha256) or (
        args.frozen and args.mode != "diagnostic"
    ):
        parser.error(
            "--frozen and --frozen-sha256 must be supplied together in diagnostic mode"
        )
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
        evidence["status"] = execute(args, evidence)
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
