"""Run and score topology-matched saturated SMT placement blocks."""

import argparse
from fractions import Fraction
from pathlib import Path
import signal
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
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
from hardware import discover
from saturated_audit import audit, read_rows
from saturated_capture import main as capture
from saturated_smt_matrix import POLICIES, WORKLOADS

ARMS = {
    "isolated-ts": ("ts",),
    "isolated-ves": ("ves",),
    "isolated-ves-peer": ("ves",),
    "siblings": ("ts", "ves"),
    "separate": ("ts", "ves"),
}
BASELINES = {
    "siblings": {"ts": "isolated-ts", "ves": "isolated-ves"},
    "separate": {"ts": "isolated-ts", "ves": "isolated-ves-peer"},
}
MIN_TAIL_SAMPLES = 1000


class Unsupported(ValueError):
    pass


def configuration(design):
    names = design["workload"].split("+")
    if len(names) != 2 or any(name not in WORKLOADS[:-1] for name in names):
        raise ValueError("the design requires two active kernels")
    if (
        design["policy"] not in POLICIES
        or type(design["schema_version"]) is not int
        or design["schema_version"] != 1
    ):
        raise ValueError("unknown design schema or policy")
    for key, low, high in (
        ("steps", 1, 10_000_000),
        ("footprint_kib", 0, 2_097_152),
        ("seconds", 30, 120),
        ("seed_base", 0, 2**32 - 41),
        ("repetitions", 10, 40),
        ("starvation_budget_ns", 1, 120_000_000_000),
    ):
        value = design[key]
        if type(value) is not int or not low <= value <= high:
            raise ValueError(f"{key} outside supported bounds")
    if design["repetitions"] % 10:
        raise ValueError("use complete ten-block order cycles")
    arms = tuple(ARMS)
    orders = [arms[index:] + arms[:index] for index in range(len(arms))]
    return [*orders, *(order[::-1] for order in orders)]


def class_metrics(report, arm, *, require_backlog=True):
    classes = {
        label: (core["primary"], core["peer"], row)
        for core in report["cores"]
        for label, row in core["classes"].items()
    }
    if tuple(sorted(classes)) != ARMS[arm] or len(report["cores"]) != (
        2 if arm == "separate" else 1
    ):
        raise ValueError("captured classes differ from planned arm")
    if require_backlog and not report["queue_saturation_observed"]:
        raise ValueError("confirmed runnable backlog below saturation floor")
    return classes


def evaluate(blocks, starvation_budget_ns):
    results = {}
    failed_starvation = []
    for mode, baselines in BASELINES.items():
        rates, latencies = {cls: [] for cls in baselines}, {
            cls: [] for cls in baselines
        }
        fairness = []
        for index, block in enumerate(blocks):
            ratios = []
            for cls, baseline in baselines.items():
                reference = block[baseline][cls]
                shared = block[mode][cls]
                if reference[:2] != shared[:2]:
                    raise ValueError(
                        "shared and isolated physical-core placement differs"
                    )
                fixed, candidate = reference[2], shared[2]
                rates[cls].append((fixed["samples"], candidate["samples"]))
                latencies[cls].append(
                    tuple(
                        (
                            row["publication_to_retirement_ns"]["p99"]
                            if row["samples"] >= MIN_TAIL_SAMPLES
                            else None
                        )
                        for row in (fixed, candidate)
                    )
                )
                gap = candidate["progress_diagnostics"][
                    "longest_backlogged_retirement_gap_ns"
                ]
                if gap is not None and gap > starvation_budget_ns:
                    failed_starvation.append(
                        {"arm": mode, "block": index, "class": cls, "gap_ns": gap}
                    )
                if fixed["samples"]:
                    ratios.append(Fraction(candidate["samples"], fixed["samples"]))
            squared = sum(value**2 for value in ratios)
            fairness.append(
                float(sum(ratios) ** 2 / (len(baselines) * squared))
                if len(ratios) == len(baselines) and squared
                else None
            )
        results[mode] = {
            "comparisons": {
                cls: {
                    "interference": compare_metric("throughput", rates[cls]),
                    "p99": compare_metric("p99", latencies[cls]),
                }
                for cls in baselines
            },
            "aggregate_completion_throughput": compare_metric(
                "throughput",
                [
                    tuple(a + b for a, b in zip(ts, ves))
                    for ts, ves in zip(rates["ts"], rates["ves"])
                ],
            ),
            "jain_normalized_isolation_satisfaction_by_block": fairness,
        }
    statuses = {
        metric["status"]
        for result in results.values()
        for cls in result["comparisons"].values()
        for metric in cls.values()
    } | {
        result["aggregate_completion_throughput"]["status"]
        for result in results.values()
    }
    return {
        "status": (
            "FAIL"
            if failed_starvation or "fail" in statuses
            else "PASS" if statuses == {"pass"} else "INCONCLUSIVE"
        ),
        "placements": results,
        "starvation_budget_ns": starvation_budget_ns,
        "starvation_violations": failed_starvation,
    }


def run_arm(args, design, arm, seed, warmup, seconds, out, evidence, *, offered_rate=0):
    frozen_environment = evidence["environment"]
    if stable_environment() != frozen_environment:
        raise ValueError("effective environment changed before capture")
    binary = bind(args.binary, design["binary_sha256"])
    patch = bind(args.patch, design["patch_sha256"])
    cache = bind(args.cache, design["cache_sha256"])
    entry = {"path": out.name, "arm": arm, "seed": seed, "status": "INVALID"}
    evidence["captures"].append(entry)
    code = capture(
        [
            "--out",
            str(out),
            "--candidate-patch",
            str(patch),
            "--cmake-cache",
            str(cache),
            str(binary),
            "2" if arm == "separate" else "1",
            design["policy"],
            "50",
            str(warmup),
            str(seconds),
            str(design["steps"]),
            design["workload"],
            str(design["footprint_kib"]),
            str(seed),
            str(offered_rate),
            "0",
            f"matrix-{arm}",
        ]
    )
    receipt_path = out / "environment.json"
    entry["environment_sha256"] = file_digest(receipt_path)
    entry["exit_code"] = code
    if code == 77:
        entry["status"] = "UNSUPPORTED"
        raise Unsupported(f"{arm} unavailable on the effective host")
    if code != 0:
        raise ValueError(f"{arm} capture failed with exit {code}")
    if stable_environment() != frozen_environment:
        raise ValueError("effective environment changed during capture")
    receipt = decode_json(receipt_path.read_bytes())
    trace = out / "trace.jsonl"
    if (
        receipt["binary_sha256"] != design["binary_sha256"]
        or receipt["candidate_diff_sha256"] != design["patch_sha256"]
        or receipt["cmake_cache_sha256"] != design["cache_sha256"]
        or receipt["trace_sha256"] != file_digest(trace)
    ):
        raise ValueError("capture digest differs from frozen design or trace")
    with trace.open() as stream:
        report = audit(read_rows(stream), receipt, progress_diagnostics=True)
    if offered_rate:
        if report["mode"] != "open-loop":
            raise ValueError("fixed-rate arm did not produce open-loop evidence")
        report["provenance_pins_matched"] = True
    write_json(out / "audit.json", report)
    entry["trace_sha256"] = receipt["trace_sha256"]
    entry["audit_sha256"] = file_digest(out / "audit.json")
    if report["placement_mode"] != f"matrix-{arm}" or report["seconds"] != seconds:
        raise ValueError("captured arm or duration differs from design")
    metrics = class_metrics(report, arm, require_backlog=not offered_rate)
    entry["status"] = "PASS"
    return metrics


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        raw = read_pinned(args.design, args.design_sha256)
        design = decode_json(raw)
        orders = configuration(design)
        environment = stable_environment()
        (args.out / "design.json").write_bytes(raw)
        write_json(args.out / "hardware.json", discover())
        evidence.update(
            lock=lock,
            design_sha256=digest(raw),
            environment=environment,
            hardware_sha256=file_digest(args.out / "hardware.json"),
        )
        frozen = {
            "orders": orders,
            "thresholds": {
                name: str(GUARDRAILS[name][1]) for name in ("throughput", "p99")
            },
            "min_tail_samples": MIN_TAIL_SAMPLES,
            "warmup_seconds": 10,
            "qualification_seed": design["seed_base"],
            "evaluation_seeds": list(
                range(
                    design["seed_base"] + 1,
                    design["seed_base"] + design["repetitions"] + 1,
                )
            ),
        }
        write_json(args.out / "frozen.json", frozen)
        evidence["frozen_sha256"] = file_digest(args.out / "frozen.json")
        for arm in ARMS:
            run_arm(
                args,
                design,
                arm,
                design["seed_base"],
                0,
                1,
                args.out / f"qualification-{arm}",
                evidence,
            )
        evidence["qualification"] = {"status": "PASS"}
        if args.mode == "qualification":
            return "PASS"
        blocks = []
        for index, seed in enumerate(frozen["evaluation_seeds"]):
            block = {}
            for arm in orders[index % len(orders)]:
                block[arm] = run_arm(
                    args,
                    design,
                    arm,
                    seed,
                    10,
                    design["seconds"],
                    args.out / f"block-{index:02}-{arm}",
                    evidence,
                )
            blocks.append(block)
            evidence["completed_blocks"] = len(blocks)
        evidence["statistical_evaluation"] = evaluate(
            blocks, design["starvation_budget_ns"]
        )
        return "PASS"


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
        "qualification": {"status": "NOT_RUN"},
        "statistical_evaluation": {"status": "NOT_RUN"},
        "completed_blocks": 0,
        "captures": [],
    }
    try:
        evidence["status"] = execute(args, evidence)
    except Unsupported as error:
        evidence.update(status="UNSUPPORTED", reason=str(error))
    except BlockingIOError:
        evidence.update(status="NOT_RUN", reason="host measurement lock busy")
    except (OSError, ValueError, KeyError, TypeError, KeyboardInterrupt) as error:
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
