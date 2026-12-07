"""Run the local three-profile allocator comparison against installed fixtures."""

import argparse
import hashlib
import itertools
import json
import os
from pathlib import Path
import platform
import random
import statistics
import subprocess
import sys
import time


MODES = ("system", "fixed", "adaptive")


def percentile(values, proportion):
    ordered = sorted(values)
    return ordered[round((len(ordered) - 1) * proportion)] if ordered else None


def interval(values, rng):
    means = [statistics.mean(rng.choices(values, k=len(values))) for _ in range(5000)]
    return {
        "mean": statistics.mean(values),
        "ci95": [percentile(means, 0.025), percentile(means, 0.975)],
    }


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


def run(command, prefix, timeout):
    print(" ".join(map(str, command)), flush=True)
    with prefix.with_suffix(".jsonl").open("x") as output:
        with prefix.with_suffix(".stderr").open("x") as errors:
            subprocess.run(
                command, stdout=output, stderr=errors, timeout=timeout, check=True
            )
    return read_trace(prefix)


def read_trace(prefix):
    return [
        json.loads(line)
        for line in prefix.with_suffix(".jsonl").read_text().splitlines()
    ]


def measure(records, mode, count, warmup, duration):
    summary, *offers = records
    if (
        summary["type"] != "summary"
        or summary["mode"] != mode
        or summary["timed_out"] is not False
        or summary["offers"] != count
        or summary["warmup_ms"] != warmup
        or summary["measurement_ms"] != duration
        or len(offers) != count
    ):
        raise ValueError(f"{mode} summary did not match the requested run")
    for index, event in enumerate(offers):
        if (
            event["type"] != "offer"
            or event["index"] != index
            or event["scheduler"] != ("ves" if index % 2 else "ts")
            or event["scheduled_ns"] != index * summary["period_us"] * 1000
            or event["outcome"] not in ("value", "busy", "full", "stopped")
            or not 0
            <= event["scheduled_ns"]
            <= event["attempt_ns"]
            <= event["completion_ns"]
        ):
            raise ValueError(f"invalid {mode} offer {index}")

    start = warmup * 1_000_000
    end = (warmup + duration) * 1_000_000
    measured = [event for event in offers if start <= event["scheduled_ns"] < end]
    outcome_counts = {outcome: 0 for outcome in ("value", "busy", "full", "stopped")}
    latency = []
    completed_in_window = 0
    for event in measured:
        outcome_counts[event["outcome"]] += 1
        if event["outcome"] == "value":
            latency.append(event["completion_ns"] - event["scheduled_ns"])
            completed_in_window += event["completion_ns"] < end
    if not completed_in_window:
        raise ValueError(f"{mode} completed no work within the measurement window")
    return {
        "offers": len(measured),
        "outcomes": outcome_counts,
        "completed_per_second": completed_in_window * 1000 / duration,
        "p99_ns": percentile(latency, 0.99),
    }


def read_optional(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def host_identity(args):
    cpus = sorted(os.sched_getaffinity(0))
    return {
        "kernel": platform.uname()._asdict(),
        "affinity": cpus,
        "siblings": {
            cpu: read_optional(
                f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list"
            )
            for cpu in cpus
        },
        "frequency_governor": {
            cpu: read_optional(
                f"/sys/devices/system/cpu/cpu{cpu}/cpufreq/scaling_governor"
            )
            for cpu in cpus
        },
        "thp": read_optional("/sys/kernel/mm/transparent_hugepage/enabled"),
        "memory": read_optional("/proc/meminfo"),
        "load": os.getloadavg(),
        "temperature_millidegrees": {
            str(path): read_optional(path)
            for path in Path("/sys/class/hwmon").glob("hwmon*/temp*_input")
        },
        "binary_sha256": {
            str(path): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in (args.scheduler, args.pressure)
        },
        "build_provenance": args.provenance.read_text(),
        "pmu": "not collected by the installed scheduler fixture",
    }


def adaptive_usage(prefix):
    usage = json.loads(prefix.with_suffix(".stderr").read_text())
    if (
        not 0 < usage["cached_or_reserved"] <= usage["committed"]
        or usage["debt"] != 0
        or usage["allocations"] <= 0
        or usage["allocations"] != usage["deallocations"]
    ):
        raise ValueError("invalid adaptive cache provenance or accounting")
    return usage


def report_for(runs, reclaim, rng):
    report = {
        "runs": runs,
        "reclamation": reclaim,
        "intervals": {},
        "paired_effects": {},
    }
    for metric in ("completed_per_second", "p99_ns"):
        report["intervals"][metric] = {
            mode: interval([sample[metric] for sample in samples], rng)
            for mode, samples in runs.items()
        }
        report["paired_effects"][metric] = {
            mode: interval(
                [
                    100 * (adaptive[metric] / baseline[metric] - 1)
                    for adaptive, baseline in zip(
                        runs["adaptive"], runs[mode], strict=True
                    )
                ],
                rng,
            )
            for mode in ("system", "fixed")
        }
    return report


def replay(directory):
    protocol = json.loads((directory / "protocol.json").read_text())
    warmup = protocol["warmup_ms"]
    duration = protocol["measurement_ms"]
    period = protocol["period_us"]
    count = ((warmup + duration) * 1000 + period - 1) // period
    runs = {mode: [] for mode in MODES}
    for repetition in range(1, protocol["repetitions"] + 1):
        for mode in MODES:
            prefix = directory / f"{repetition:02d}-{mode}"
            metrics = measure(read_trace(prefix), mode, count, warmup, duration)
            if mode == "adaptive":
                metrics["adaptive"] = adaptive_usage(prefix)
            runs[mode].append(metrics)
    reclaim = read_trace(directory / "reclamation")[0]
    return report_for(runs, reclaim, random.Random(protocol["seed"]))


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--replay":
        print(json.dumps(replay(Path(sys.argv[2])), indent=2, sort_keys=True))
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scheduler", type=Path, required=True)
    parser.add_argument("--pressure", type=Path, required=True)
    parser.add_argument("--provenance", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--workers", type=int, default=2)
    parser.add_argument("--warmup-ms", type=int, default=10_000)
    parser.add_argument("--measurement-ms", type=int, default=30_000)
    parser.add_argument("--period-us", type=int, default=5000)
    parser.add_argument("--repetitions", type=int, default=15)
    parser.add_argument("--reclaim-seconds", type=int, default=1800)
    parser.add_argument("--seed", type=int, default=271828)
    args = parser.parse_args()
    total_us = (args.warmup_ms + args.measurement_ms) * 1000
    if (
        min(args.period_us, args.measurement_ms, args.repetitions, args.reclaim_seconds)
        < 1
    ):
        parser.error(
            "period, measurement, repetitions and reclamation duration must be positive"
        )
    count = (total_us + args.period_us - 1) // args.period_us
    if not 2 <= count <= 10_000 or args.warmup_ms * 1000 > (count - 1) * args.period_us:
        parser.error(
            "choose a period that produces 2–10000 offers with a measurement phase"
        )

    args.output.mkdir()
    write_json(args.output / "host-start.json", host_identity(args))
    write_json(
        args.output / "protocol.json",
        vars(args)
        | {
            key: str(value)
            for key, value in vars(args).items()
            if isinstance(value, Path)
        },
    )
    rng = random.Random(args.seed)
    orders = list(itertools.permutations(MODES))
    runs = {mode: [] for mode in MODES}
    for repetition in range(args.repetitions):
        if repetition % len(orders) == 0:
            rng.shuffle(orders)
        for mode in orders[repetition % len(orders)]:
            prefix = args.output / f"{repetition + 1:02d}-{mode}"
            records = run(
                [
                    args.scheduler,
                    "open-loop",
                    mode,
                    str(args.workers),
                    str(count),
                    str(args.period_us),
                    "10000",
                    str(args.warmup_ms),
                    str(args.measurement_ms),
                ],
                prefix,
                total_us / 1_000_000 + 30,
            )
            metrics = measure(records, mode, count, args.warmup_ms, args.measurement_ms)
            if mode == "adaptive":
                metrics["adaptive"] = adaptive_usage(prefix)
            runs[mode].append(metrics)
            write_json(prefix.with_suffix(".metrics.json"), metrics)

    for mode in MODES:
        records = run([args.pressure, mode], args.output / f"pressure-{mode}", 30)
        pressure = records[0]
        source = "system" if mode == "system" else "extent"
        if (
            pressure["mode"] != mode
            or not pressure["data_valid"]
            or pressure["allocation_provenance"][source] != pressure["successes"]
            or pressure["final_live_bytes"] != 0
        ):
            raise ValueError(f"invalid {mode} pressure result")

    started = time.monotonic()
    reclaim = run(
        [args.pressure, "adaptive", str(args.reclaim_seconds)],
        args.output / "reclamation",
        args.reclaim_seconds + 60,
    )[0]
    if (
        time.monotonic() - started < args.reclaim_seconds
        or reclaim["elapsed_ms"] < args.reclaim_seconds * 1000
        or reclaim["cycles"] < 2
        or reclaim["final_live_bytes"] != 0
        or reclaim["cache_debt"] != 0
        or reclaim["data_valid"] is not True
    ):
        raise ValueError("reclamation loop did not finish in a valid state")

    report = report_for(runs, reclaim, rng)
    write_json(args.output / "host-end.json", host_identity(args))
    write_json(args.output / "summary.json", report)


if __name__ == "__main__":
    main()
