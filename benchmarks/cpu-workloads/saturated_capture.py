#!/usr/bin/env python3
"""Preserve a fresh development trial, including unsuccessful attempts."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from hardware import parse_cpu_list
from research import launch
from profiling import (
    native_command,
    read_native_capture,
    read_stat_capture,
    record_command,
    record_event_results,
    recorded_events,
    resource_snapshot,
    stat_command,
)

SCOPE = {"scope": "development-only", "release_score": None}


def command(*argv):
    try:
        result = subprocess.run(argv, capture_output=True, text=True, timeout=10)
        return {
            "exit_code": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
    except (OSError, subprocess.TimeoutExpired) as error:
        return {"exit_code": None, "error": str(error)}


def read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def digest(path):
    summary = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            summary.update(chunk)
    return summary.hexdigest()


def cpu_metric(name):
    return {
        str(cpu): read(f"/sys/devices/system/cpu/cpu{cpu}/{name}")
        for cpu in sorted(os.sched_getaffinity(0))
    }


def snapshot():
    return {
        "monotonic_ns": time.monotonic_ns(),
        "load_average": os.getloadavg(),
        "load_stat": read("/proc/stat"),
        "scaling_cur_freq_khz": cpu_metric("cpufreq/scaling_cur_freq"),
        "temperature_millidegrees_c": {
            str(path): read(path)
            for path in sorted(Path("/sys/class/hwmon").glob("hwmon*/temp*_input"))
        },
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--candidate-patch", type=Path, required=True)
    parser.add_argument("--cmake-cache", type=Path, required=True)
    profiling = parser.add_mutually_exclusive_group()
    profiling.add_argument(
        "--perf", action="store_true", help="capture raw perf stat counters"
    )
    profiling.add_argument("--native-perf", type=Path, help="native counter collector")
    profiling.add_argument(
        "--structured-perf-stat",
        action="store_true",
        help="capture raw perf stat and parse counter availability",
    )
    profiling.add_argument(
        "--perf-record",
        action="append",
        metavar="EVENT",
        help="record an explicit diagnostic perf event, repeat for more events",
    )
    parser.add_argument(
        "--perf-record-cpus",
        help="explicit CPU list for diagnostic system-wide recording",
    )
    parser.add_argument(
        "--ebpf-artifact",
        type=Path,
        help="retain an externally captured diagnostic artifact",
    )
    parser.add_argument("binary", type=Path)
    parser.add_argument("trial", nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    record_cpus = []
    if args.perf_record_cpus is not None:
        try:
            record_cpus = parse_cpu_list(args.perf_record_cpus)
        except ValueError as error:
            parser.error(str(error))
        if (
            not args.perf_record
            or not record_cpus
            or not set(record_cpus) <= os.sched_getaffinity(0)
        ):
            parser.error(
                "system-wide recording requires --perf-record and CPUs in the current affinity"
            )
    binary = args.binary.resolve(strict=True)
    patch = args.candidate_patch.resolve(strict=True)
    cache = args.cmake_cache.resolve(strict=True)
    args.out.mkdir(exist_ok=False)
    argv = [str(binary), *args.trial]
    compiler = next(
        (
            line.partition("=")[2]
            for line in cache.read_text().splitlines()
            if line.startswith("CMAKE_CXX_COMPILER:")
        ),
        None,
    )
    receipt = {
        **SCOPE,
        "argv": argv,
        "binary_sha256": digest(binary),
        "candidate_diff_sha256": digest(patch),
        "cmake_cache_sha256": digest(cache),
        "revision": command("git", "rev-parse", "HEAD"),
        "working_tree": command("git", "status", "--short"),
        "compiler": command(compiler, "--version") if compiler else None,
        "kernel": platform.uname()._asdict(),
        "boot_id": read("/proc/sys/kernel/random/boot_id"),
        "cpu": command("lscpu", "--json"),
        "effective_affinity": sorted(os.sched_getaffinity(0)),
        "siblings": cpu_metric("topology/thread_siblings_list"),
        "smt_active": read("/sys/devices/system/cpu/smt/active"),
        "governors": cpu_metric("cpufreq/scaling_governor"),
        "memory": read("/proc/meminfo"),
        "bios": read("/sys/class/dmi/id/bios_version"),
        "memory_speed": command("dmidecode", "--type", "memory"),
        "perf_event_paranoid": read("/proc/sys/kernel/perf_event_paranoid"),
        "effective_frequency": None,
        "dram_bandwidth": None,
        "before": snapshot(),
        "pmu_capture": "requested" if args.perf else "not-requested",
    }
    if args.ebpf_artifact:
        retained = args.out / "ebpf-artifact"
        try:
            shutil.copyfile(args.ebpf_artifact, retained)
        except OSError as error:
            receipt["ebpf"] = {
                "status": "unavailable",
                "reason": "external-artifact-read-failed",
                "errno": error.errno,
            }
        else:
            receipt["ebpf"] = {
                "status": "available",
                "execution_mode": "diagnostic",
                "provenance": "external-unverified",
                "sha256": digest(retained),
            }
    if args.perf or args.structured_perf_stat:
        argv = stat_command(
            args.out / "perf.csv",
            (
                "cycles",
                "instructions",
                "cache-misses",
                "branch-misses",
                "context-switches",
                "cpu-migrations",
            ),
            argv,
            raw=args.structured_perf_stat,
        )
        if args.structured_perf_stat:
            receipt["pmu_capture"] = "structured-stat"
            receipt["profiling_before"] = resource_snapshot()
    elif args.native_perf:
        argv = native_command(args.native_perf, args.out / "native-counters.json", argv)
        receipt["pmu_capture"] = "native-counters"
        receipt["profiling_before"] = resource_snapshot()
    elif args.perf_record:
        argv = record_command(
            args.out / "perf.data", args.perf_record, argv, cpus=record_cpus
        )
        receipt["pmu_capture"] = "diagnostic-recording"
        receipt["profiling_before"] = resource_snapshot()

    trace = args.out / "trace.jsonl"
    try:
        receipt["exit_code"] = launch(
            argv,
            trace,
            args.out / "stderr.log",
            360,
            env=(
                (os.environ | {"LC_ALL": "C"})
                if args.structured_perf_stat or args.perf_record
                else None
            ),
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        receipt.update(exit_code=None, execution_error=str(error))
        if isinstance(error, InterruptedError):
            receipt["interrupted"] = True
    receipt.update(
        after=snapshot(), trace_sha256=digest(trace) if trace.exists() else None
    )
    if args.perf:
        stats = args.out / "perf.csv"
        receipt["perf_sha256"] = digest(stats) if stats.exists() else None
    elif args.structured_perf_stat:
        stats = args.out / "perf.csv"
        receipt["profiling"] = read_stat_capture(stats)
        if receipt["exit_code"] != 0:
            receipt["profiling"]["status"] = "invalid"
            receipt["profiling"]["reason"] = "profiler-or-workload-failed"
        receipt["profiling_sha256"] = digest(stats) if stats.exists() else None
        receipt["profiling_after"] = resource_snapshot()
    elif args.native_perf:
        counters = args.out / "native-counters.json"
        receipt["profiling"] = read_native_capture(counters)
        receipt["profiling_sha256"] = digest(counters) if counters.exists() else None
        receipt["profiling_after"] = resource_snapshot()
    elif args.perf_record:
        data = args.out / "perf.data"
        recorded = (
            data.exists() and data.stat().st_size > 0 and receipt["exit_code"] == 0
        )
        observed = recorded_events(data) if recorded else None
        diagnostics = (args.out / "stderr.log").read_text(errors="replace")
        outcomes = record_event_results(args.perf_record, observed, diagnostics)
        retained = sum(event["status"] == "available" for event in outcomes)
        receipt["profiling"] = {
            "schema_version": 1,
            "execution_mode": "diagnostic",
            "requested_events": args.perf_record,
            "scope": "system-wide-selected-cpus" if record_cpus else "workload",
            "cpus": record_cpus,
            "status": (
                "available"
                if retained == len(outcomes)
                else "partial" if retained else "unavailable"
            ),
            "retained_event_names": sorted(observed) if observed is not None else None,
            "event_outcomes": outcomes,
        }
        if recorded and observed is None:
            receipt["profiling"]["reason"] = "recorded-event-list-unavailable"
        receipt["profiling_sha256"] = digest(data) if data.exists() else None
        receipt["profiling_after"] = resource_snapshot()
    (args.out / "environment.json").write_text(json.dumps(receipt, indent=2) + "\n")
    return receipt["exit_code"] if receipt["exit_code"] is not None else 1


if __name__ == "__main__":
    raise SystemExit(main())
