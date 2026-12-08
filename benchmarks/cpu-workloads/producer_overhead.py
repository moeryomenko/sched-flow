"""Run paired diagnostic-on/off replays; never use results as release evidence."""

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


def run(args, env):
    try:
        completed = subprocess.run(
            [sys.executable, "-B", str(DRIVER), *map(str, args)],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        return {
            "returncode": completed.returncode,
            "stdout": completed.stdout,
            "stderr": completed.stderr,
        }
    except subprocess.TimeoutExpired as error:
        return {
            "returncode": None,
            "stdout": str(error.stdout or ""),
            "stderr": str(error.stderr or ""),
            "error": "timeout",
        }


def p99(receipt, fixture):
    events = receipt["events"]
    offers = fixture["offers"]
    if len(events) != len(offers) or any("submit_ns" not in event for event in events):
        return None
    values = sorted(
        event["submit_ns"] - offer["offer_ns"]
        for event, offer in zip(events, offers, strict=True)
    )
    return values[math.ceil(0.99 * len(values)) - 1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--pairs", type=int, default=30)
    parser.add_argument("--seed", type=int, default=817291)
    parser.add_argument(
        "--workload", choices=("mixed", "chase", "affine-chase"), default="mixed"
    )
    parser.add_argument("--count", type=int, default=8)
    parser.add_argument("--spacing-ns", type=int, default=8_000_000)
    parser.add_argument("--window-ns", type=int, default=80_000_000)
    args = parser.parse_args()
    if args.pairs < 2 or args.pairs % 2:
        parser.error("pairs must be an even number of at least two")
    args.output.mkdir(parents=True, exist_ok=False)
    rng = random.Random(args.seed)
    order = [False, True] * (args.pairs // 2)
    rng.shuffle(order)
    seeds = rng.sample(range(1, 2**32), args.pairs)
    env = os.environ.copy()
    env.pop("SCHED_FLOW_PRODUCER_DIAG", None)
    attempts = []
    differences = []
    all_differences = []
    for index, (first_on, fixture_seed) in enumerate(zip(order, seeds, strict=True)):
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
            env,
        )
        pair = {
            "index": index,
            "seed": fixture_seed,
            "order": [],
            "generation": generated,
            "runs": {},
        }
        attempts.append(pair)
        if generated["returncode"] != 0:
            continue
        fixture_path = args.output / f"fixture-{index:03d}.json"
        fixture_path.write_text(generated["stdout"])
        fixture = json.loads(generated["stdout"])
        metrics = {}
        eligible = {}
        for enabled in (first_on, not first_on):
            arm = "on" if enabled else "off"
            pair["order"].append(arm)
            run_env = env.copy()
            if enabled:
                run_env["SCHED_FLOW_PRODUCER_DIAG"] = "1"
            result = run(("replay", fixture_path, args.binary.resolve()), run_env)
            pair["runs"][arm] = result
            if result["returncode"] == 0:
                receipt = json.loads(result["stdout"])
                metrics[arm] = p99(receipt, fixture)
                eligible[arm] = receipt.get("capture_gate_pass") is True
                if enabled and not any(
                    line.startswith("producer_diag_meta,") and line.endswith(",1")
                    for line in result["stderr"].splitlines()
                ):
                    metrics[arm] = None
        pair["p99_ns"] = metrics
        pair["development_capture_gate_pass"] = eligible
        if metrics.get("on") is not None and metrics.get("off") is not None:
            difference = metrics["on"] - metrics["off"]
            all_differences.append(difference)
            if eligible.get("on") and eligible.get("off"):
                differences.append(difference)
        (args.output / f"pair-{index:03d}.json").write_text(json.dumps(pair, indent=2))
    interval = None
    if len(all_differences) >= 30:
        boot = sorted(
            statistics.mean(rng.choices(all_differences, k=len(all_differences)))
            for _ in range(10_000)
        )
        interval = [boot[249], boot[9749]]
    summary = {
        "kind": "diagnostic-only",
        "seed": args.seed,
        "requested_pairs": args.pairs,
        "workload": args.workload,
        "count": args.count,
        "spacing_ns": args.spacing_ns,
        "window_ns": args.window_ns,
        "development_gate_pairs": len(differences),
        "complete_pairs": len(all_differences),
        "all_complete_mean_p99_difference_ns": (
            statistics.mean(all_differences) if all_differences else None
        ),
        "development_gate_mean_p99_difference_ns": (
            statistics.mean(differences) if differences else None
        ),
        "complete_pair_paired_bootstrap_95pct_ns": interval,
        "attempts": attempts,
    }
    (args.output / "summary.json").write_text(json.dumps(summary, indent=2))
    print(
        json.dumps({key: value for key, value in summary.items() if key != "attempts"})
    )


if __name__ == "__main__":
    main()
