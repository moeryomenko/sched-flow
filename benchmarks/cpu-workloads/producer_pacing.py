"""Run fresh paired producer pacing replays; never emit release evidence."""

import argparse
import json
import math
import os
import random
import statistics
import subprocess
import sys
from pathlib import Path

DRIVER = Path(__file__).with_name("cpu_workloads.py")


def run(arguments, environment):
    try:
        result = subprocess.run(
            [sys.executable, "-B", str(DRIVER), *map(str, arguments)],
            capture_output=True,
            text=True,
            env=environment,
            timeout=30,
        )
        return {
            "returncode": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
    except subprocess.TimeoutExpired as error:
        return {
            "returncode": None,
            "stdout": str(error.stdout or ""),
            "stderr": str(error.stderr or ""),
            "error": "timeout",
        }


def metric(receipt, fixture, diagnostic):
    events, offers = receipt["events"], fixture["offers"]
    if len(events) != len(offers) or any("submit_ns" not in event for event in events):
        return None
    lags = sorted(
        event["submit_ns"] - offer["offer_ns"]
        for event, offer in zip(events, offers, strict=True)
    )
    meta = next(
        (
            line.split(",")
            for line in diagnostic.splitlines()
            if line.startswith("producer_diag_meta,")
        ),
        None,
    )
    if meta is None or len(meta) != 19 or meta[16] != "1":
        return None
    return {
        "producer_lag_p99_ns": lags[math.ceil(0.99 * len(lags)) - 1],
        "producer_thread_cpu_ns": int(meta[15]) - int(meta[14]),
        "capture_gate_pass": receipt.get("capture_gate_pass") is True,
        "worker_cpu_ns": receipt["resources"]["pre_serialization_cpu_ns"],
        "completed": receipt["runtime_counts"]["delivered"],
        "submitted": receipt["runtime_counts"]["offered"],
    }


def bootstrap(values, rng):
    if len(values) < 30:
        return None
    samples = sorted(
        statistics.mean(rng.choices(values, k=len(values))) for _ in range(10_000)
    )
    return [samples[249], samples[9749]]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument(
        "--arm", choices=("clock-nanosleep", "hybrid", "spin-only"), required=True
    )
    parser.add_argument("--spin-ns", type=int)
    parser.add_argument("--pairs", type=int, default=30)
    parser.add_argument("--seed", type=int, default=817294)
    parser.add_argument("--phase", choices=("pilot", "held-out"), required=True)
    parser.add_argument(
        "--workload", choices=("mixed", "chase", "affine-chase"), default="mixed"
    )
    parser.add_argument("--count", type=int, default=8)
    parser.add_argument("--spacing-ns", type=int, default=8_000_000)
    parser.add_argument("--window-ns", type=int, default=80_000_000)
    parser.add_argument("--throughput-margin-percent", type=float, default=2.0)
    args = parser.parse_args()
    if args.pairs < 2 or args.pairs % 2:
        parser.error("pairs must be an even number of at least two")
    if args.throughput_margin_percent < 0:
        parser.error("throughput regression margin must be nonnegative")
    if (args.arm == "hybrid") != (args.spin_ns is not None):
        parser.error("--spin-ns is required only for the hybrid arm")
    if args.spin_ns is not None and args.spin_ns not in (
        5_000,
        10_000,
        25_000,
        50_000,
        100_000,
        200_000,
    ):
        parser.error("unsupported hybrid spin window")
    args.output.mkdir(parents=True, exist_ok=False)
    rng = random.Random(args.seed)
    candidate_first = [False, True] * (args.pairs // 2)
    rng.shuffle(candidate_first)
    seeds = rng.sample(range(1, 2**32), args.pairs)
    environment = os.environ.copy()
    environment.pop("SCHED_FLOW_PRODUCER_DIAG", None)
    environment.pop("SCHED_FLOW_PRODUCER_PACING", None)
    environment.pop("SCHED_FLOW_PRODUCER_SPIN_NS", None)
    attempts, lag_differences, cpu_differences, throughput_differences = [], [], [], []
    gate_pairs = 0
    equal_work_pairs = 0
    for index, (first, fixture_seed) in enumerate(
        zip(candidate_first, seeds, strict=True)
    ):
        generated = run(
            (
                "generate",
                "--workload",
                args.workload,
                "--count",
                args.count,
                "--spacing-ns",
                args.spacing_ns,
                "--window-ns",
                args.window_ns,
                "--seed",
                fixture_seed,
            ),
            environment,
        )
        pair = {
            "index": index,
            "seed": fixture_seed,
            "order": [],
            "generation": generated,
            "runs": {},
            "metrics": {},
        }
        attempts.append(pair)
        if generated["returncode"] != 0:
            continue
        fixture_path = args.output / f"fixture-{index:03d}.json"
        fixture_path.write_text(generated["stdout"])
        fixture = json.loads(generated["stdout"])
        metrics = {}
        arms = (("candidate", args.arm), ("baseline", "sleep-until"))
        if not first:
            arms = tuple(reversed(arms))
        for label, arm in arms:
            pair["order"].append(label)
            run_environment = environment.copy()
            run_environment["SCHED_FLOW_PRODUCER_DIAG"] = "1"
            run_environment["SCHED_FLOW_PRODUCER_PACING"] = arm
            if arm == "hybrid":
                run_environment["SCHED_FLOW_PRODUCER_SPIN_NS"] = str(args.spin_ns)
            result = run(
                ("replay", fixture_path, args.binary.resolve()), run_environment
            )
            pair["runs"][label] = result
            if result["returncode"] == 0:
                metrics[label] = metric(
                    json.loads(result["stdout"]), fixture, result["stderr"]
                )
        pair["metrics"] = metrics
        candidate, baseline = metrics.get("candidate"), metrics.get("baseline")
        if candidate and baseline:
            lag_differences.append(
                candidate["producer_lag_p99_ns"] - baseline["producer_lag_p99_ns"]
            )
            cpu_differences.append(
                candidate["producer_thread_cpu_ns"] - baseline["producer_thread_cpu_ns"]
            )
            pair["equal_offered_work"] = (
                candidate["submitted"] == baseline["submitted"]
                and candidate["completed"] == baseline["completed"]
            )
            equal_work_pairs += pair["equal_offered_work"]
            base_rate = baseline["completed"] / args.window_ns
            candidate_rate = candidate["completed"] / args.window_ns
            throughput_differences.append(
                100 * (candidate_rate - base_rate) / base_rate if base_rate else None
            )
            gate_pairs += (
                candidate["capture_gate_pass"] and baseline["capture_gate_pass"]
            )
        (args.output / f"pair-{index:03d}.json").write_text(json.dumps(pair, indent=2))
    summary = {
        "kind": "diagnostic-only",
        "phase": args.phase,
        "arm": args.arm,
        "spin_ns": args.spin_ns,
        "seed": args.seed,
        "requested_pairs": args.pairs,
        "predeclared_throughput_regression_margin_percent": args.throughput_margin_percent,
        "complete_pairs": len(lag_differences),
        "gate_passing_pairs": gate_pairs,
        "equal_offered_work_pairs": equal_work_pairs,
        "throughput_difference_percent": (
            statistics.mean(
                [value for value in throughput_differences if value is not None]
            )
            if any(value is not None for value in throughput_differences)
            else None
        ),
        "p99_lag_difference_ns": (
            statistics.mean(lag_differences) if lag_differences else None
        ),
        "p99_lag_difference_bootstrap_95pct_ns": bootstrap(lag_differences, rng),
        "producer_cpu_difference_ns": (
            statistics.mean(cpu_differences) if cpu_differences else None
        ),
        "producer_cpu_difference_bootstrap_95pct_ns": bootstrap(cpu_differences, rng),
        "attempts": attempts,
    }
    (args.output / "summary.json").write_text(json.dumps(summary, indent=2))
    print(
        json.dumps({key: value for key, value in summary.items() if key != "attempts"})
    )


if __name__ == "__main__":
    main()
