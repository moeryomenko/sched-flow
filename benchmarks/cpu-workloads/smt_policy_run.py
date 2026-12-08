"""Compare the three permit policies on a fixed, audited saturated placement."""

import argparse
from itertools import permutations
import json
from pathlib import Path
import signal

from smt_matrix_run import (
    MIN_TAIL_SAMPLES,
    Unsupported,
    configuration,
    run_arm,
)
from research import (
    decode_json,
    digest,
    discover,
    file_digest,
    interrupt,
    measurement_lock,
    read_pinned,
    stable_environment,
    write_json,
)
from saturated_stats import (
    POLICIES,
    analyze,
    upper_verdict,
    validate,
    validate_deadline_config,
    validate_open_loop,
)

ARM_ORDERS = tuple(permutations(POLICIES))
THROUGHPUT_FLOOR = 0.97
BENEFICIAL_FLOOR = 1.05
P99_CEILING = 1.10


def validate_design(design):
    if design["placement"] not in ("siblings", "separate"):
        raise ValueError("policy comparison requires a matched shared placement")
    if type(design["beneficial"]) is not bool:
        raise ValueError("declare whether the scenario is SMT-beneficial")
    repeats = design["repetitions"]
    if type(repeats) is not int or not 24 <= repeats <= 36 or repeats % len(ARM_ORDERS):
        raise ValueError(
            "require 24, 30 or 36 blocks for a complete policy order cycle"
        )
    configuration(design | {"policy": "fixed1", "repetitions": 20})
    if "deadline_config" in design or "offered_per_core_per_second" in design:
        rate = design.get("offered_per_core_per_second")
        if (
            design["placement"] != "siblings"
            or type(rate) is not int
            or not 1 <= rate <= 100_000
            or rate * (design["seconds"] + 10) > 1_000_000
            or rate * design["seconds"] // 2 < MIN_TAIL_SAMPLES
        ):
            raise ValueError(
                "fixed-rate policy comparison requires eligible sibling geometry and enough offers"
            )
        validate_deadline_config(design.get("deadline_config"))


def score_row(audit, policy, block, config_digest, design):
    rate = design.get("offered_per_core_per_second", 0)
    if (
        audit["policy"] != policy
        or audit["placement_mode"] != f"matrix-{design['placement']}"
        or audit["mode"] != ("open-loop" if rate else "saturation")
        or audit["seconds"] != design["seconds"]
        or (not rate and audit["queue_saturation_observed"] is not True)
    ):
        raise ValueError("policy audit differs from the frozen saturated trial")
    cores = audit["cores"]
    populations = [item for core in cores for item in core["classes"].items()]
    if sorted(label for label, _ in populations) != ["ts", "ves"]:
        raise ValueError("policy comparison requires one audited population per class")
    if (
        not rate
        and policy == "adaptive"
        and not all(core["usable_policy_windows"] for core in cores)
    ):
        raise ValueError("adaptive comparison requires usable controller windows")
    row = {
        "scenario": design["placement"],
        "block": block,
        "config_digest": config_digest,
    }
    if rate:
        row.update(
            schedule={
                "offered_per_core_per_second": rate,
                "warmup_seconds": 10,
                "ves_percent": 50,
            },
            audit=audit,
        )
        validate_open_loop(row)
    else:
        if any(row["samples"] < MIN_TAIL_SAMPLES for _, row in populations):
            raise ValueError("too few completions for per-class p99")
        row.update(
            {
                "policy": policy,
                "status": "valid",
                "queue_nonempty_fraction": min(
                    row["queue_nonempty_fraction"] for _, row in populations
                ),
                "trace_loss": 0,
                "errors": 0,
                "seconds": audit["seconds"],
                "completed_units": sum(row["samples"] for _, row in populations),
                "class_p99_ns": {
                    cls: row["publication_to_retirement_ns"]["p99"]
                    for cls, row in populations
                },
            }
        )
        validate(row)
    gaps = {
        cls: row["progress_diagnostics"]["longest_backlogged_retirement_gap_ns"]
        for cls, row in populations
    }
    if not rate and any(gap is None for gap in gaps.values()):
        raise ValueError("missing retirement gap under confirmed backlog")
    violations = [
        {"block": block, "policy": policy, "class": cls, "gap_ns": gap}
        for cls, gap in gaps.items()
        if gap is not None and gap > design["starvation_budget_ns"]
    ]
    return row, violations


def evaluate(rows, violations, design):
    deadline = design.get("deadline_config")
    report = analyze(rows, deadline_config=deadline)
    comparisons = report["contrasts"][design["placement"]]
    decisions = (
        {
            metric: values["verdict"]
            for metric, values in comparisons.items()
            if metric.startswith(
                ("deadline_miss_percent/adaptive/", "deadline_miss_pp/adaptive-fixed1/")
            )
            or (
                metric.startswith("all_offer_p99/")
                and metric.endswith("/adaptive/fixed1")
            )
        }
        if deadline
        else {}
    )
    for reference in () if deadline else ("fixed1", "fixed2"):
        contrast = f"adaptive/{reference}"
        floor = (
            BENEFICIAL_FLOOR
            if reference == "fixed1" and design["beneficial"]
            else THROUGHPUT_FLOOR
        )
        low, high = comparisons[f"throughput/{contrast}"]["bonferroni_ci95"]
        decisions[f"throughput/{contrast}"] = (
            "PASS" if low >= floor else "FAIL" if high < floor else "INCONCLUSIVE"
        )
        for cls in ("ts", "ves"):
            metric = f"p99/{cls}/{contrast}"
            decisions[metric] = upper_verdict(
                comparisons[metric]["bonferroni_ci95"], P99_CEILING
            )
    statuses = set(decisions.values())
    if deadline and len(decisions) != 6:
        # Two deadline metrics and one p99 contrast for each of two classes.
        statuses.add("INCONCLUSIVE")
    adaptive_starvation = any(row["policy"] == "adaptive" for row in violations)
    return {
        "status": (
            "FAIL"
            if adaptive_starvation or "FAIL" in statuses
            else "PASS" if statuses == {"PASS"} else "INCONCLUSIVE"
        ),
        "adaptive_decisions": decisions,
        "starvation_violations": violations,
        "statistics": report,
    }


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        raw = read_pinned(args.design, args.design_sha256)
        design = decode_json(raw)
        validate_design(design)
        rate = design.get("offered_per_core_per_second", 0)
        design_pin = digest(raw)
        evidence.update(
            lock=lock, design_sha256=design_pin, environment=stable_environment()
        )
        (args.out / "design.json").write_bytes(raw)
        write_json(args.out / "hardware.json", discover())
        evidence["hardware_sha256"] = file_digest(args.out / "hardware.json")
        frozen = {
            "orders": ARM_ORDERS,
            "seeds": list(
                range(
                    design["seed_base"] + 1,
                    design["seed_base"] + design["repetitions"] + 1,
                )
            ),
            "qualification_seed": design["seed_base"],
            "warmup_seconds": 10,
            "throughput_floor": THROUGHPUT_FLOOR,
            "beneficial_floor": BENEFICIAL_FLOOR,
            "p99_ceiling": P99_CEILING,
            "min_tail_samples": MIN_TAIL_SAMPLES,
        }
        if rate:
            frozen.update(
                offered_per_core_per_second=rate,
                deadline_config=design["deadline_config"],
            )
        write_json(args.out / "frozen.json", frozen)
        evidence["frozen_sha256"] = file_digest(args.out / "frozen.json")
        for policy in POLICIES:
            run_arm(
                args,
                design | {"policy": policy},
                design["placement"],
                design["seed_base"],
                0,
                1,
                args.out / f"qualification-{policy}",
                evidence,
                offered_rate=rate,
            )
        evidence["qualification"] = {"status": "PASS"}
        if args.mode == "qualification":
            return
        rows, violations = [], []
        with (args.out / "score-rows.jsonl").open("xb") as score_rows:
            for index, seed in enumerate(frozen["seeds"]):
                block_digest = digest(f"{design_pin}:{seed}".encode())
                for policy in ARM_ORDERS[index % len(ARM_ORDERS)]:
                    out = args.out / f"block-{index:02}-{policy}"
                    run_arm(
                        args,
                        design | {"policy": policy},
                        design["placement"],
                        seed,
                        10,
                        design["seconds"],
                        out,
                        evidence,
                        offered_rate=rate,
                    )
                    audit = decode_json((out / "audit.json").read_bytes())
                    row, gaps = score_row(audit, policy, index, block_digest, design)
                    # Keep each verified scorer input even if a later arm fails.
                    score_rows.write(
                        json.dumps(row, sort_keys=True, allow_nan=False).encode()
                        + b"\n"
                    )
                    score_rows.flush()
                    rows.append(row)
                    violations.extend(gaps)
                evidence["completed_blocks"] += 1
        evidence["statistical_evaluation"] = evaluate(rows, violations, design)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--patch", type=Path, required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement"), required=True
    )
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    args = parser.parse_args()
    if not args.lock.is_absolute():
        parser.error("measurement lock must be absolute")
    args.out.mkdir()
    signal.signal(signal.SIGTERM, interrupt)
    evidence = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "captures": [],
        "completed_blocks": 0,
        "qualification": {"status": "NOT_RUN"},
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        execute(args, evidence)
        evidence["status"] = "PASS"
    except Unsupported as error:
        evidence.update(status="UNSUPPORTED", reason=str(error))
    except BlockingIOError:
        evidence.update(status="NOT_RUN", reason="host measurement lock busy")
    except (OSError, KeyError, TypeError, ValueError, KeyboardInterrupt) as error:
        evidence.update(status="INVALID", reason=str(error) or "interrupted")
    finally:
        rows = args.out / "score-rows.jsonl"
        if rows.exists():
            evidence["score_rows_sha256"] = file_digest(rows)
        write_json(args.out / "evidence.json", evidence, default=float)
    if evidence["status"] != "PASS":
        return 2
    return {"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 3, "NOT_RUN": 0}[
        evidence["statistical_evaluation"]["status"]
    ]


if __name__ == "__main__":
    raise SystemExit(main())
