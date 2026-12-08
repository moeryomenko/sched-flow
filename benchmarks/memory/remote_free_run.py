"""Qualify and compare topology-bound remote-free workloads."""

import argparse
from fractions import Fraction
from pathlib import Path
import subprocess
import sys

from capacity_plan import discover, effective_placement

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
    decode_json,
    file_digest,
    launch,
    measurement_lock,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric

CASES = (
    "sibling-local-vs-ring",
    "separate-local-vs-ring",
    "ring-burst",
    "fan-in-burst",
    "fan-out-burst",
    "retire-continuous",
    "retire-bursty",
)


def design(hardware, case):
    order, peers, _ = effective_placement(hardware)
    if case in CASES[:2]:
        peer = peers["sibling" if case == CASES[0] else "separate-core"]
        return (
            None
            if peer is None
            else (
                [order[0], peer],
                [("local", "continuous", False), ("ring", "continuous", False)],
            )
        )
    if case.startswith("retire-"):
        peer = peers["separate-core"]
        return None if peer is None else ([order[0], peer], [("ring", case[7:], True)])
    route = {
        "ring-burst": "ring",
        "fan-in-burst": "many-to-one",
        "fan-out-burst": "one-to-many",
    }[case]
    if len(order) < 4:
        return None
    return order[:4], [(route, "continuous", False), (route, "bursty", False)]


def placement(row, cpu):
    if (
        row["initial_cpu"] != cpu
        or row["final_cpu"] != cpu
        or row["observed_migrations"] != 0
        or row["affinity_verified"] != 1
        or row["samples"] < 2
    ):
        raise ValueError("remote-free worker CPU placement did not verify")


def audit(row, cpus, arm, rounds):
    route, traffic, retire = arm
    if (
        row["schema_version"] != 1
        or (row["route"], row["traffic"], row["rounds"]) != (route, traffic, rounds)
        or type(row["wall_ns"]) is not int
        or row["wall_ns"] <= 0
        or len(row["workers"]) != len(cpus)
    ):
        raise ValueError("remote-free receipt does not match frozen workload")
    width, batches = (64, rounds // 8) if traffic == "bursty" else (8, rounds)
    count = width * batches
    allocators = (
        {0}
        if route == "many-to-one"
        else (
            set(range(1, len(cpus)))
            if route == "one-to-many"
            else set(range(len(cpus)))
        )
    )
    work = len(allocators) * count
    costs = dict(allocation_total_ns=0, free_total_ns=0, collect_total_ns=0)
    oldest = 0
    for worker, (entry, cpu) in enumerate(zip(row["workers"], cpus)):
        placement(entry["placement"], cpu)
        allocated = count if worker in allocators else 0
        if route == "many-to-one":
            returned = (
                max(0, (width + len(cpus) - 1 - worker) // (len(cpus) - 1)) * batches
                if worker
                else 0
            )
        elif route == "one-to-many":
            returned = work if worker == 0 else 0
        else:
            returned = count
        expected = {
            "worker": worker,
            "allocations": allocated,
            "frees": returned,
            "remote_frees": returned if route != "local" else 0,
            "collected": (
                allocated - (width if retire and worker == 0 else 0)
                if route != "local"
                else 0
            ),
        }
        if any(
            type(entry[key]) is not int or entry[key] != value
            for key, value in expected.items()
        ):
            raise ValueError(f"remote-free counts do not reconcile for worker {worker}")
        for key in (*costs, "enqueue_to_collect_upper_ns"):
            if type(entry[key]) is not int or entry[key] < 0:
                raise ValueError("invalid remote-free cost")
        for key in costs:
            costs[key] += entry[key]
        oldest = max(oldest, entry["enqueue_to_collect_upper_ns"])
    receipt = row.get("retirement")
    if retire:
        if (
            receipt["owner"] != 0
            or receipt["deferred"] != width
            or receipt["successor_collected"] != width
        ):
            raise ValueError("remote-free successor did not drain matching batch")
        placement(receipt["placement"], cpus[0])
        age = receipt["enqueue_to_collect_upper_ns"]
        cost = receipt["collect_total_ns"]
        if type(age) is not int or type(cost) is not int or not 0 <= cost <= age:
            raise ValueError("invalid successor cost")
        oldest = max(oldest, age)
        costs["collect_total_ns"] += cost
    elif receipt is not None:
        raise ValueError("unexpected worker retirement")
    return {
        "operations": work,
        "wall_ns": row["wall_ns"],
        "oldest_age_ns": oldest if route != "local" else None,
        **costs,
    }


def capture(args, design, arm, name, report):
    cpus = design["cpus"]
    route, traffic, retire = arm
    binary = bind(args.binary, args.binary_sha256)
    argv = [
        str(binary),
        route,
        traffic,
        str(args.rounds),
        str(len(cpus)),
        ",".join(map(str, cpus)),
    ]
    if retire:
        argv.append("retire-pending")
    stdout, stderr = (args.out / (name + suffix) for suffix in (".json", ".stderr"))
    entry = {"argv": argv, "stdout": stdout.name, "stderr": stderr.name}
    report["captures"].append(entry)
    if stable_environment() != report["environment"]:
        raise ValueError("effective environment changed before remote-free capture")
    code = launch(argv, stdout, stderr, 15)
    entry.update(exit_code=code, stdout_sha256=file_digest(stdout))
    if code:
        raise ValueError(f"remote-free fixture exited {code}")
    if stable_environment() != report["environment"]:
        raise ValueError("effective environment changed during remote-free capture")
    bind(binary, args.binary_sha256)
    entry["measurement"] = audit(
        decode_json(stdout.read_bytes()), cpus, arm, args.rounds
    )
    return entry["measurement"]


def evaluate(pairs):
    metrics = {
        "throughput": compare_metric(
            "throughput",
            [
                tuple(Fraction(row["operations"], row["wall_ns"]) for row in pair)
                for pair in pairs
            ],
        )
    }
    if all(row["oldest_age_ns"] is not None for pair in pairs for row in pair):
        metrics["oldest_age_ns"] = compare_metric(
            "oldest_age_ns",
            [tuple(row["oldest_age_ns"] for row in pair) for pair in pairs],
        )
    statuses = {row["status"] for row in metrics.values()}
    return {
        "status": (
            "FAIL"
            if "fail" in statuses
            else "PASS" if statuses == {"pass"} else "INCONCLUSIVE"
        ),
        "comparisons": metrics,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--case", choices=CASES, required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement"), required=True
    )
    parser.add_argument("--rounds", type=int, default=128)
    parser.add_argument("--repetitions", type=int, default=8, choices=range(6, 33, 2))
    args = parser.parse_args()
    if not 8 <= args.rounds <= 4096 or args.rounds % 8:
        parser.error("--rounds must be a multiple of eight between 8 and 4096")
    if args.case.startswith("retire-") and args.mode == "measurement":
        parser.error(
            "retirement profiles qualify the successor without paired wall timing"
        )
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "case": args.case,
        "binary_sha256": args.binary_sha256,
        "captures": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            hardware = discover()
            setup = design(hardware, args.case)
            if setup is None:
                report.update(
                    status="UNSUPPORTED", reason="required-topology-unavailable"
                )
            else:
                cpus, arms = setup
                frozen = {
                    "cpus": cpus,
                    "arms": arms,
                    "rounds": args.rounds,
                    "repetitions": args.repetitions,
                    "order": [[0, 1], [1, 0]],
                    "thresholds": {
                        name: str(GUARDRAILS[name][1])
                        for name in ("throughput", "oldest_age_ns")
                    },
                }
                write_json(args.out / "frozen.json", frozen)
                write_json(args.out / "hardware.json", hardware)
                report.update(
                    environment=stable_environment(),
                    frozen_sha256=file_digest(args.out / "frozen.json"),
                    hardware_sha256=file_digest(args.out / "hardware.json"),
                )
                for index, arm in enumerate(arms):
                    capture(args, frozen, arm, f"qualification-{index}", report)
                if args.mode == "measurement":
                    pairs = []
                    for index in range(args.repetitions):
                        rows = {
                            role: capture(
                                args,
                                frozen,
                                arms[role],
                                f"pair-{index:02}-{role}",
                                report,
                            )
                            for role in frozen["order"][index % 2]
                        }
                        pairs.append((rows[0], rows[1]))
                    report["statistical_evaluation"] = evaluate(pairs)
                report["status"] = "PASS"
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
    if report["status"] != "PASS":
        return 2
    return {"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 3, "NOT_RUN": 0}[
        report["statistical_evaluation"]["status"]
    ]


if __name__ == "__main__":
    raise SystemExit(main())
