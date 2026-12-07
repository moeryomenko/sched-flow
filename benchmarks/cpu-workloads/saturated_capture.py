#!/usr/bin/env python3
"""Preserve a fresh development trial, including unsuccessful attempts."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import time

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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--candidate-patch", type=Path, required=True)
    parser.add_argument("--cmake-cache", type=Path, required=True)
    parser.add_argument(
        "--perf", action="store_true", help="capture raw perf stat counters"
    )
    parser.add_argument("binary", type=Path)
    parser.add_argument("trial", nargs=argparse.REMAINDER)
    args = parser.parse_args()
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
    if args.perf:
        argv = [
            shutil.which("perf") or "perf",
            "stat",
            "-x",
            ";",
            "-o",
            str((args.out / "perf.csv").resolve()),
            "-e",
            "cycles,instructions,cache-misses,branch-misses,context-switches,cpu-migrations",
            "--",
            *argv,
        ]

    trace = args.out / "trace.jsonl"
    with trace.open("wb") as stdout, (args.out / "stderr.log").open("wb") as stderr:
        try:
            with subprocess.Popen(
                argv, stdout=stdout, stderr=stderr, start_new_session=True
            ) as process:
                try:
                    receipt["exit_code"] = process.wait(timeout=360)
                except subprocess.TimeoutExpired as error:
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    process.wait()
                    receipt.update(exit_code=None, execution_error=str(error))
        except OSError as error:
            receipt.update(exit_code=None, execution_error=str(error))
    receipt.update(after=snapshot(), trace_sha256=digest(trace))
    if args.perf:
        stats = args.out / "perf.csv"
        receipt["perf_sha256"] = digest(stats) if stats.exists() else None
    (args.out / "environment.json").write_text(json.dumps(receipt, indent=2) + "\n")
    return receipt["exit_code"] if receipt["exit_code"] is not None else 1


if __name__ == "__main__":
    raise SystemExit(main())
