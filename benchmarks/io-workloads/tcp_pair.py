"""Compare verified one-shot and multishot loopback cohorts under one host lock."""

import argparse
from fractions import Fraction
from pathlib import Path
import signal
import subprocess

from tcp_cohort import execute as run_cohort
from replay import validate_ledger
from research import (
    decode_json,
    digest,
    file_digest,
    interrupt,
    measurement_lock,
    read_pinned,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric


ARMS = ("one-shot", "multishot")


def compare_cohorts(pairs):
    def metrics(paired_workers):
        rates, misses = [], []
        for fixed, candidate in paired_workers:
            rates.append(tuple(row["on_time"] for row in (fixed, candidate)))
            misses.append(
                tuple(
                    (
                        Fraction(row["deadline_failures"], row["deadlines_due"])
                        if row["deadlines_due"]
                        else None
                    )
                    for row in (fixed, candidate)
                )
            )
        return {
            "on_time_goodput": compare_metric("goodput", rates),
            "deadline_failure": compare_metric("deadline_failure", misses),
        }

    workers = [
        metrics(
            [
                (fixed["workers"][index], candidate["workers"][index])
                for fixed, candidate in pairs
            ]
        )
        for index in range(len(pairs[0][0]["workers"]))
    ]
    aggregate = []
    for fixed, candidate in pairs:
        aggregate.append(
            tuple(
                {
                    key: sum(worker[key] for worker in row["workers"])
                    for key in ("on_time", "deadline_failures", "deadlines_due")
                }
                for row in (fixed, candidate)
            )
        )
    combined = metrics(aggregate)
    decisions = {
        report["status"] for scope in [combined, *workers] for report in scope.values()
    }
    return {
        "status": (
            "FAIL"
            if "fail" in decisions
            else "PASS" if decisions == {"pass"} else "INCONCLUSIVE"
        ),
        "aggregate": combined,
        "by_connection": workers,
        "extreme_latency_percentiles": {
            "status": "UNSUPPORTED",
            "reason": "bounded-per-process-observations",
        },
    }


def freeze(args, evidence):
    raw = read_pinned(args.design, args.design_sha256)
    design = decode_json(raw)
    repeats = design["repetitions"]
    if (
        type(design["schema_version"]) is not int
        or design["schema_version"] != 1
        or type(repeats) is not int
        or not 6 <= repeats <= 32
        or repeats % 2
        or not 1 <= len(design["connections"]) <= 8
    ):
        raise ValueError("invalid TCP paired design")
    binary_hash = file_digest(args.binary)
    if binary_hash != design["binary_sha256"]:
        raise ValueError("TCP binary does not match design pin")
    directory = args.design.resolve().parent
    bases = []
    for item in design["connections"]:
        ledger = decode_json(read_pinned(directory / item["ledger"], item["sha256"]))
        validate_ledger(ledger)
        if ledger["kind"] != "tcp":
            raise ValueError("the paired design requires TCP ledgers")
        bases.append((ledger, item["cpu"]))
    width = len(bases)
    all_seeds = [
        (ledger["seed"] + slot * width) % 256
        for slot in range(repeats + 1)
        for ledger, _ in bases
    ]
    if len(set(all_seeds)) != len(all_seeds):
        raise ValueError("paired runs reuse one or more effective TCP frame inputs")
    (args.out / "design.json").write_bytes(raw)
    evidence.update(
        design_sha256=digest(raw),
        binary_sha256=binary_hash,
        thresholds={
            name: str(GUARDRAILS[name][1]) for name in ("goodput", "deadline_failure")
        },
    )
    return design, bases


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        design, bases = freeze(args, evidence)
        environment = stable_environment()
        evidence.update(lock=lock, environment=environment)
        pairs = []
        last = 0 if args.mode == "qualification" else design["repetitions"]
        for slot in range(last + 1):
            directory = args.out / f"slot-{slot:02}"
            directory.mkdir()
            connections = []
            for index, (ledger, cpu) in enumerate(bases):
                effective = (ledger["seed"] + slot * len(bases)) % 256
                path = directory / f"ledger-{index:02}.json"
                write_json(path, ledger | {"seed": effective})
                connections.append(
                    {"cpu": cpu, "ledger": path.name, "sha256": file_digest(path)}
                )
            order = ARMS if slot % 2 else ARMS[::-1]
            arms = {}
            for backend in order:
                if stable_environment() != environment:
                    raise ValueError("execution environment drifted")
                cohort = {
                    "schema_version": 1,
                    "binary_sha256": design["binary_sha256"],
                    "frame_bytes": design["frame_bytes"],
                    "connections": connections,
                    "backend": backend,
                }
                if "receive_pause_ns" in design:
                    cohort["receive_pause_ns"] = design["receive_pause_ns"]
                cohort_path = directory / f"{backend}.json"
                write_json(cohort_path, cohort)
                destination = directory / backend
                destination.mkdir()
                receipt = {
                    "captures": [],
                    "statistical_evaluation": {"status": "NOT_RUN"},
                }
                arm = {
                    "phase": "qualification" if slot == 0 else "measurement",
                    "pair": slot,
                    "backend": backend,
                    "status": "INVALID",
                }
                evidence["attempts"].append(arm)
                options = argparse.Namespace(
                    design=cohort_path,
                    design_sha256=file_digest(cohort_path),
                    binary=args.binary,
                    out=destination,
                    lock=args.lock,
                    profiler=None,
                )
                try:
                    arm["status"] = run_cohort(options, receipt, held_lock=lock)
                finally:
                    receipt["status"] = arm["status"]
                    artifact = destination / "evidence.json"
                    write_json(artifact, receipt)
                    arm.update(
                        path=str(artifact.relative_to(args.out)),
                        sha256=file_digest(artifact),
                    )
                if arm["status"] == "PASS":
                    arms[backend] = receipt["cohort"]
            if len(arms) != 2:
                return "INCONCLUSIVE"
            if slot == 0:
                evidence["qualification"] = {"status": "PASS"}
            else:
                pairs.append(tuple(arms[backend] for backend in ARMS))
        if pairs:
            evidence["statistical_evaluation"] = compare_cohorts(pairs)
        return "PASS"


def exit_status(evidence):
    if evidence["status"] != "PASS":
        return 2
    return {"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 3, "NOT_RUN": 0}[
        evidence["statistical_evaluation"]["status"]
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement"), required=True
    )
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
        "execution_mode": args.mode,
        "attempts": [],
        "scope": "independent-ipv4-loopback-listeners",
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
    return exit_status(evidence)


if __name__ == "__main__":
    raise SystemExit(main())
