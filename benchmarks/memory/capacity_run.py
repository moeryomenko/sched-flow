"""Qualify and compare the fixed and adaptive allocator fixture."""

import argparse
from fractions import Fraction
import os
from pathlib import Path
import signal
import subprocess
import sys

from capacity_plan import demand_fairness, discover, plan, worker_core_groups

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

ARMS = ("fixed", "adaptive")


def requests_per_owner(lifetime, batches):
    if lifetime == "short":
        return batches
    if lifetime == "mixed":
        return batches + 3 * (batches // 2)
    if lifetime == "heavy-tailed":
        return batches + 7 * ((batches + 7) // 8)
    raise ValueError("unknown allocation batch profile")


def class_count(count, threshold, stride, offset):
    periods, remainder = divmod(count, 100)
    return periods * threshold + sum(
        (index * stride + offset) % 100 < threshold for index in range(remainder)
    )


def planned_lifetimes(lifetime, batches):
    if lifetime == "short":
        return []
    start, stride, hold = (1, 4, 2) if lifetime == "mixed" else (0, 8, 7)
    return [
        min(hold, batches - 1 - index) for index in range(start, batches - 1, stride)
    ]


def audit_budget_epochs(row, transition, policy, budget, batches):
    midpoint = batches // 2
    initial = budget // 4 if transition == "budget-recovery" else budget
    target = (
        initial
        if policy == "fixed"
        else budget // 4 if transition == "budget-reduction" else budget
    )
    for key, value in {
        "phase_transition": transition,
        "transition_round": midpoint,
        "initial_budget_bytes": initial,
        "final_phase_budget_bytes": target,
    }.items():
        if type(row.get(key)) is not type(value) or row[key] != value:
            raise ValueError(f"allocator budget transition differs from planned {key}")
    if policy == "fixed":
        if "credit_epochs" in row:
            raise ValueError("fixed allocator receipt contains adaptive credit epochs")
        return {"status": "fixed-budget", "budget_bytes": initial}
    epochs = row["credit_epochs"]
    if not isinstance(epochs, list) or len(epochs) != batches:
        raise ValueError("incomplete allocator credit epochs")
    for index, epoch in enumerate(epochs):
        configured = initial if index < midpoint else target
        if (
            epoch["round"] != index
            or epoch["target_bytes"] != configured
            or any(
                type(epoch[key]) is not int or epoch[key] < 0
                for key in (
                    "committed_bytes",
                    "cached_or_reserved_bytes",
                    "debt_bytes",
                    "remote_pending_bytes",
                )
            )
            or not epoch["cached_or_reserved_bytes"]
            <= epoch["committed_bytes"]
            <= budget
            or epoch["debt_bytes"] != max(0, epoch["committed_bytes"] - configured)
        ):
            raise ValueError(
                "allocator credit epoch contradicts its target or hard ceiling"
            )
    changed = epochs[midpoint:]
    last_debt = max(
        (epoch["round"] for epoch in changed if epoch["debt_bytes"]),
        default=midpoint - 1,
    )
    settlement = last_debt + 1
    before = epochs[midpoint - 1]["committed_bytes"]
    committed = [before, *(epoch["committed_bytes"] for epoch in changed)]
    directions = [
        right > left for left, right in zip(committed, committed[1:]) if right != left
    ]
    return {
        "status": "available",
        "target_bytes": target,
        "sampled_debt_free_suffix_rounds_to_target": (
            settlement - midpoint if settlement < batches else None
        ),
        "sampled_peak_debt_bytes": max(epoch["debt_bytes"] for epoch in changed),
        "sampled_final_committed_bytes": changed[-1]["committed_bytes"],
        "sampled_committed_before_transition_bytes": before,
        "sampled_rounds_to_first_expansion": next(
            (
                epoch["round"] - midpoint
                for epoch in changed
                if epoch["committed_bytes"] > before
            ),
            None,
        ),
        "sampled_committed_direction_changes": sum(
            left != right for left, right in zip(directions, directions[1:])
        ),
    }


def audit_capture(row, case, policy, seed, batches):
    cpus = case["worker_cpus"]
    size = case["object_bytes"]
    budget = (len(cpus) + 1) * 65536
    transition = case.get("phase_transition", "none")
    expected = {
        "schema_version": 1,
        "policy": policy,
        "seed": seed,
        "batches": batches,
        "budget_bytes": budget,
        **{
            key: case[key]
            for key in (
                "object_bytes",
                "lifetime",
                "remote_free_percent",
                "ves_percent",
            )
        },
    }
    for key, value in expected.items():
        if type(row.get(key)) is not type(value) or row[key] != value:
            raise ValueError(f"allocator receipt differs from planned {key}")
    if (
        "worker_core_groups" in case
        and row.get("worker_core_groups") != case["worker_core_groups"]
    ):
        raise ValueError("allocator receipt differs from planned core groups")
    allocation_route = "shared-scheduler" if size > 4096 else "worker-cache"
    if row["allocation_route"] != allocation_route:
        raise ValueError("allocator receipt used the wrong allocation route")
    system_allocations = 0
    owners = row["owners"]
    if (
        len(owners) != len(cpus)
        or type(row["wall_ns"]) is not int
        or row["wall_ns"] <= 0
    ):
        raise ValueError("allocator receipt has incomplete owner or clock evidence")
    eligible = requests_per_owner(case["lifetime"], batches)
    lifetimes = planned_lifetimes(case["lifetime"], batches)
    retiring = transition == "worker-retirement"
    midpoint = batches // 2
    if retiring and (len(cpus) < 2 or batches < 4 or case["lifetime"] != "short"):
        raise ValueError("invalid worker-retirement fixture")
    planned_maximum = (
        min(3, batches - midpoint) if retiring else max(lifetimes, default=0)
    )
    offered = planned_remote = 0
    allocated = freed = remote = cross_round = maximum_hold = 0
    for slot, (entry, cpu) in enumerate(zip(owners, cpus)):
        pos = entry["placement"]
        retires = retiring and slot == len(cpus) - 1
        demand = midpoint if retires else eligible
        offered += demand
        remote_percent = case["remote_free_percent"]
        offset = slot * 17 + seed
        planned_remote += class_count(demand, remote_percent, 61, offset)
        if retires:
            planned_remote += 1 - int(
                ((midpoint - 1) * 61 + offset) % 100 < remote_percent
            )
        elif retiring and len(cpus) == 2:
            planned_remote -= class_count(
                batches - midpoint, remote_percent, 61, midpoint * 61 + offset
            )
        if entry.get("retired_round") != (midpoint if retires else None) or entry.get(
            "post_retirement_remote_frees", 0
        ) != int(retiring and slot == 0):
            raise ValueError("worker retirement or late remote free is unverified")
        if (
            entry["slot"] != slot
            or entry["generation"] != 1
            or entry["active"] is not True
            or entry["eligible_bytes"] != demand * size
            or entry["vector_requests"]
            != class_count(demand, case["ves_percent"], 37, slot * 13 + seed)
            or pos["affinity_verified"] is not True
            or pos["initial_cpu"] != cpu
            or pos["final_cpu"] != cpu
            or pos["observed_migrations"] != 0
        ):
            raise ValueError(
                "allocator receipt has unmatched demand, class mix or placement"
            )
        for key in (
            "satisfied_bytes",
            "system_allocations",
            "freed",
            "remote_frees",
            "allocation_total_ns",
            "free_total_ns",
            "cross_round_frees",
            "max_held_rounds",
        ):
            if type(entry[key]) is not int or entry[key] < 0:
                raise ValueError(f"invalid allocator {key}")
        if entry["satisfied_bytes"] % size or entry["remote_frees"] > entry["freed"]:
            raise ValueError("allocator counts have inconsistent units")
        if (
            entry["cross_round_frees"] > entry["freed"]
            or entry["max_held_rounds"] > planned_maximum
            or bool(entry["cross_round_frees"]) != bool(entry["max_held_rounds"])
        ):
            raise ValueError("allocator lifetime evidence is inconsistent")
        successful = entry["satisfied_bytes"] // size
        expected_system = successful if allocation_route == "shared-scheduler" else 0
        if entry["system_allocations"] != expected_system:
            raise ValueError("allocator receipt has unmatched system fallback work")
        system_allocations += entry["system_allocations"]
        allocated += successful
        freed += entry["freed"]
        remote += entry["remote_frees"]
        cross_round += entry["cross_round_frees"]
        maximum_hold = max(maximum_hold, entry["max_held_rounds"])
    if allocated == 0 or allocated != freed or allocated > offered:
        raise ValueError("allocator receipt has unmatched or empty completion work")
    planned_cross_round = 1 if retiring else len(cpus) * len(lifetimes)
    if not max(
        0, planned_cross_round - (offered - allocated)
    ) <= cross_round <= planned_cross_round or (
        allocated == offered and maximum_hold != planned_maximum
    ):
        raise ValueError("allocator fixture did not exercise the planned lifetimes")
    if not max(0, planned_remote - (offered - allocated)) <= remote <= planned_remote:
        raise ValueError("remote-free accounting differs from eligible work")
    rss = row["process_peak_rss"]
    if rss["unit"] != "bytes" or rss["status"] not in ("available", "unavailable"):
        raise ValueError("invalid process RSS receipt")
    if rss["status"] == "available":
        if (
            any(
                type(rss[k]) is not int or rss[k] < 0
                for k in ("before", "after", "increase")
            )
            or rss["before"] == 0
            or rss["after"] - rss["before"] != rss["increase"]
        ):
            raise ValueError("inconsistent process RSS high-water increment")
    elif not rss.get("reason"):
        raise ValueError("missing process RSS unavailability reason")
    diagnostics = {"process_peak_rss": rss}
    if policy == "fixed":
        diagnostics["allocator_tracking"] = {
            "status": "unavailable",
            "reason": "fixed-worker-resource-does-not-expose-these-metrics",
        }
    if policy == "adaptive":
        for key in (
            "sampled_peak_committed_bytes",
            "sampled_peak_cached_or_reserved_bytes",
        ):
            if type(row[key]) is not int or not 0 <= row[key] <= budget:
                raise ValueError("sampled allocator capacity exceeded the budget")
        backlog_age, fragmentation, usable, requested = (
            row[key]
            for key in (
                "sampled_peak_remote_backlog_age_ns",
                "sampled_peak_internal_fragmentation_bytes",
                "fragmentation_sample_usable_bytes",
                "fragmentation_sample_requested_bytes",
            )
        )
        if (
            any(
                type(value) is not int or value < 0
                for value in (backlog_age, fragmentation, usable, requested)
            )
            or usable - requested != fragmentation
            or (not requested and usable)
        ):
            raise ValueError("invalid adaptive backlog or fragmentation receipt")
        diagnostics["allocator_tracking"] = {
            "status": "available",
            "sampled_peak_remote_backlog_age_ns": backlog_age,
            "sampled_peak_internal_fragmentation": (
                {
                    "status": "available",
                    "unit": "bytes",
                    "value": fragmentation,
                    "usable_bytes": usable,
                    "requested_bytes": requested,
                }
                if requested
                else {"status": "unavailable", "reason": "no-live-allocation-sample"}
            ),
        }
        if row["final_remote_pending"] != 0 or row["final_debt_bytes"] != 0:
            raise ValueError("allocator retirement is incomplete")
    credit = (
        audit_budget_epochs(row, transition, policy, budget, batches)
        if transition != "none"
        else None
    )
    return {
        "offered": offered,
        "allocated": allocated,
        "allocation_route": allocation_route,
        "system_allocations": system_allocations,
        "system_allocation_bytes": system_allocations * size,
        "remote_frees": remote,
        "post_retirement_remote_frees": int(retiring),
        "cross_round_frees": cross_round,
        "max_held_rounds": maximum_hold,
        "diagnostics": diagnostics,
        "wall_ns": row["wall_ns"],
        "demand_satisfaction": demand_fairness(owners),
        **({"credit_transition": credit} if credit is not None else {}),
    }


def evaluate(pairs):
    metrics = {
        "throughput": compare_metric(
            "throughput",
            [
                tuple(Fraction(row["allocated"], row["wall_ns"]) for row in pair)
                for pair in pairs
            ],
        ),
        "allocation_failure_fraction": compare_metric(
            "rejection",
            [
                tuple(1 - Fraction(row["allocated"], row["offered"]) for row in pair)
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


def capture(args, case, role, seed, stem, evidence):
    binary = bind(args.binary, args.binary_sha256)
    stdout, stderr = (args.out / (stem + ext) for ext in (".json", ".stderr"))
    argv = [
        str(binary),
        role,
        str(case["workers"]),
        str(case["object_bytes"]),
        str(args.batches),
        str(case["remote_free_percent"]),
        str(case["ves_percent"]),
        case["lifetime"],
        ",".join(map(str, case["worker_cpus"])),
        str(seed),
        case["phase_transition"],
        ",".join(
            "-" if group is None else str(group) for group in case["worker_core_groups"]
        ),
    ]
    if args.mode == "diagnostic":
        argv.append("diagnostic")
    entry = {
        "capture": stdout.name,
        "stderr": stderr.name,
        "argv": argv,
        "status": "INVALID",
    }
    evidence["captures"].append(entry)
    try:
        if stable_environment() != evidence["environment"]:
            raise ValueError("effective environment changed before allocator capture")
        code = launch(argv, stdout, stderr, 20)
        entry["exit_code"] = code
        if code:
            raise ValueError(f"{stem} exited {code}")
        if stable_environment() != evidence["environment"]:
            raise ValueError("effective environment changed during allocator capture")
        bind(binary, args.binary_sha256)
        row = decode_json(stdout.read_bytes())
        if row.get("detailed_statistics") is not (args.mode == "diagnostic"):
            raise ValueError("allocator receipt used the wrong instrumentation mode")
        entry["measurement"] = audit_capture(row, case, role, seed, args.batches)
        entry["status"] = "PASS"
        return entry["measurement"]
    finally:
        if stdout.exists():
            entry["capture_sha256"] = file_digest(stdout)
        if stderr.exists():
            entry["stderr_sha256"] = file_digest(stderr)


def execute(args, evidence):
    with measurement_lock(args.lock, timeout=args.lock_wait_seconds) as lock:
        raw = read_pinned(args.plan, args.plan_sha256)
        matrix = decode_json(raw)
        (case,) = (row for row in matrix["cases"] if row["id"] == args.case)
        if case["status"] == "UNSUPPORTED":
            evidence.update(status="UNSUPPORTED", reason=case["reason"])
            return
        if case["phase_transition"] != "none" and args.batches < 2:
            raise ValueError("phase transition requires at least two batches")
        hardware = discover()
        current = plan(hardware, case["seed"])
        if case not in current["cases"] or not set(
            case["worker_cpus"]
        ) <= os.sched_getaffinity(0):
            raise ValueError("planned allocator case differs from the effective host")
        if case["seed"] + args.repetitions >= 2**32:
            raise ValueError("seed range cannot reserve independent evaluation seeds")
        case = case | {
            "worker_core_groups": worker_core_groups(hardware, case["worker_cpus"])
        }
        (args.out / "plan.json").write_bytes(raw)
        write_json(args.out / "hardware.json", hardware)
        evidence.update(
            lock=lock,
            environment=stable_environment(),
            plan_sha256=digest(raw),
            binary_sha256=args.binary_sha256,
            hardware_sha256=file_digest(args.out / "hardware.json"),
        )
        frozen = {
            "case": case,
            "batches": args.batches,
            "orders": [ARMS, ARMS[::-1]],
            "qualification_seed": case["seed"],
            "evaluation_seeds": list(
                range(case["seed"] + 1, case["seed"] + args.repetitions + 1)
            ),
            "thresholds": {
                name: str(GUARDRAILS[name][1]) for name in ("throughput", "rejection")
            },
        }
        write_json(args.out / "frozen.json", frozen)
        evidence["frozen_sha256"] = file_digest(args.out / "frozen.json")
        for role in ARMS:
            capture(args, case, role, case["seed"], f"qualification-{role}", evidence)
        evidence["qualification"] = {"status": "PASS"}
        if args.mode == "measurement":
            pairs = []
            for index, seed in enumerate(frozen["evaluation_seeds"]):
                rows = {
                    role: capture(
                        args, case, role, seed, f"pair-{index:02}-{role}", evidence
                    )
                    for role in frozen["orders"][index % 2]
                }
                pairs.append(tuple(rows[role] for role in ARMS))
            evidence["statistical_evaluation"] = evaluate(pairs)
        evidence["status"] = "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--plan-sha256", required=True)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--case", required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement", "diagnostic"), required=True
    )
    parser.add_argument("--batches", type=int, default=100)
    parser.add_argument("--repetitions", type=int, default=8)
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    parser.add_argument("--lock-wait-seconds", type=int, default=0)
    args = parser.parse_args()
    if (
        not args.lock.is_absolute()
        or not 0 <= args.lock_wait_seconds <= 3600
        or not 1 <= args.batches <= 10000
        or not 6 <= args.repetitions <= 32
        or args.repetitions % 2
    ):
        parser.error("invalid shared lock, batches or counterbalanced repetition count")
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
