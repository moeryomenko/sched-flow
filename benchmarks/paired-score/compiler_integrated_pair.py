"""Measure compiler variants on held-out open-loop native DAG ledgers."""

import argparse
from fractions import Fraction
import os
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

from compiler_experiment import artifact, check_build_pair, check_training
from research import (
    decode_json,
    file_digest,
    measurement_lock,
    read_pinned,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "sample-workloads"))
from integrated_run import create, replay

DAG = "driver/sched-flow-integrated-dag"


def evaluate(pairs):
    metrics = {
        "goodput": compare_metric(
            "goodput",
            [
                tuple(Fraction(row["deadline_met"], row["window_ns"]) for row in pair)
                for pair in pairs
            ],
        ),
        "deadline_failure": compare_metric(
            "deadline_failure",
            [
                tuple(Fraction(row["deadline_missed"], row["offered"]) for row in pair)
                for pair in pairs
            ],
        ),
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


def experiment(args, report):
    baseline, left = artifact(
        args.baseline, args.baseline_sha256, "baseline", target=DAG
    )
    candidate, right = artifact(args.candidate, args.candidate_sha256, target=DAG)
    check_build_pair(baseline, candidate)
    qualification_seed = 601
    seeds = list(range(801, 801 + args.repetitions))
    if candidate["variant"] == "pgo-use":
        if not args.training or not args.training_sha256:
            raise ValueError("PGO evaluation needs its pinned training receipt")
        training = decode_json(read_pinned(args.training, args.training_sha256))
        check_training(training, baseline, candidate, (qualification_seed, *seeds))
    frozen = {
        "workload": "dag",
        "profile": "steady",
        "cpu": args.cpu,
        "count": 32,
        "spacing_ns": 200_000,
        "window_ns": 60_000_000,
        "deadline_ns": 10_000_000,
        "qualification_seed": qualification_seed,
        "evaluation_seeds": seeds,
        "candidate_variant": candidate["variant"],
        "baseline_sha256": args.baseline_sha256,
        "candidate_sha256": args.candidate_sha256,
        "training_sha256": args.training_sha256,
        "thresholds": {
            name: str(GUARDRAILS[name][1]) for name in ("goodput", "deadline_failure")
        },
    }
    write_json(args.out / "frozen.json", frozen)
    report.update(
        frozen_sha256=file_digest(args.out / "frozen.json"),
        candidate_variant=candidate["variant"],
        environment=stable_environment(),
    )
    arms = (left, right)

    def pair(seed, order, stem):
        config = SimpleNamespace(**(frozen | {"seed": seed}))
        ledger = create(config)
        ledger_path = args.out / (stem + "-ledger.json")
        write_json(ledger_path, ledger)
        raw = ledger_path.read_bytes()
        rows = {}
        for role in order:
            if stable_environment() != report["environment"]:
                raise ValueError(
                    "compiler experiment environment changed before DAG capture"
                )
            capture, qualification, classes = replay(config, ledger, raw, arms[role])
            if stable_environment() != report["environment"]:
                raise ValueError(
                    "compiler experiment environment changed during DAG capture"
                )
            output = args.out / f"{stem}-{role}.json"
            write_json(output, capture)
            row = classes["dag"] | {"window_ns": ledger["window_ns"]}
            report["captures"].append(
                {
                    "arm": role,
                    "seed": seed,
                    "ledger": ledger_path.name,
                    "ledger_sha256": file_digest(ledger_path),
                    "capture": output.name,
                    "capture_sha256": file_digest(output),
                    "qualification": qualification,
                    "useful_work": row,
                }
            )
            if not row["completed_by_cutoff"]:
                raise ValueError("compiler variant had no useful DAG completions")
            rows[role] = row
        return rows[0], rows[1]

    pair(qualification_seed, (0, 1), "qualification")
    pairs = [
        pair(seed, (0, 1) if i % 2 == 0 else (1, 0), f"pair-{i:02d}")
        for i, seed in enumerate(seeds)
    ]
    artifact(args.baseline, args.baseline_sha256, "baseline", target=DAG)
    artifact(args.candidate, args.candidate_sha256, target=DAG)
    report.update(status="PASS", statistical_evaluation=evaluate(pairs))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for side in ("baseline", "candidate", "training"):
        parser.add_argument(f"--{side}", type=Path, required=side != "training")
        parser.add_argument(f"--{side}-sha256", required=side != "training")
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--repetitions", type=int, default=8, choices=range(6, 33, 2))
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "measurement",
        "captures": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            args.cpu = min(os.sched_getaffinity(0)) if args.cpu is None else args.cpu
            if args.cpu not in os.sched_getaffinity(0):
                raise ValueError("DAG CPU outside effective mask")
            experiment(args, report)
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
        write_json(args.out / "evidence.json", report, default=float)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
