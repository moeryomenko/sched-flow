"""Reaudit an archived SMT placement experiment and reconstruct its decision."""

import argparse
import json
from pathlib import Path

from smt_matrix_run import (
    ARMS,
    MIN_TAIL_SAMPLES,
    GUARDRAILS,
    audit,
    class_metrics,
    configuration,
    decode_json,
    evaluate,
    file_digest,
    read_pinned,
    read_rows,
)


def expected_captures(design, orders, mode):
    yield [(f"qualification-{arm}", arm, design["seed_base"], 0, 1) for arm in ARMS]
    if mode == "measurement":
        for block in range(design["repetitions"]):
            yield [
                (
                    f"block-{block:02}-{arm}",
                    arm,
                    design["seed_base"] + block + 1,
                    10,
                    design["seconds"],
                )
                for arm in orders[block % len(orders)]
            ]


def normalize(value):
    return json.loads(json.dumps(value, default=float, allow_nan=False))


def recheck_capture(root, design, expected, entry):
    name, arm, seed, warmup, duration = expected
    if (
        entry.get("path") != name
        or entry.get("arm") != arm
        or type(entry.get("seed")) is not int
        or entry["seed"] != seed
        or entry.get("status") != "PASS"
        or type(entry.get("exit_code")) is not int
        or entry["exit_code"] != 0
    ):
        raise ValueError(f"{name} capture receipt differs from the frozen order")
    directory = root / name
    raw_receipt = read_pinned(
        directory / "environment.json", entry["environment_sha256"]
    )
    receipt = decode_json(raw_receipt)
    trace = directory / "trace.jsonl"
    if (
        type(receipt.get("exit_code")) is not int
        or receipt["exit_code"] != 0
        or receipt["binary_sha256"] != design["binary_sha256"]
        or receipt["candidate_diff_sha256"] != design["patch_sha256"]
        or receipt["cmake_cache_sha256"] != design["cache_sha256"]
        or receipt["trace_sha256"] != entry["trace_sha256"]
        or file_digest(trace) != entry["trace_sha256"]
    ):
        raise ValueError(
            f"{name} trace or build identity differs from its capture receipt"
        )
    argv = [
        "2" if arm == "separate" else "1",
        design["policy"],
        "50",
        str(warmup),
        str(duration),
        str(design["steps"]),
        design["workload"],
        str(design["footprint_kib"]),
        str(seed),
        "0",
        "0",
        f"matrix-{arm}",
    ]
    if receipt["argv"][1:] != argv:
        raise ValueError(f"{name} command differs from its frozen geometry")
    saved_audit = decode_json(
        read_pinned(directory / "audit.json", entry["audit_sha256"])
    )
    with trace.open() as stream:
        report = audit(read_rows(stream), receipt, progress_diagnostics=True)
    if normalize(report) != saved_audit:
        raise ValueError(f"{name} saved audit differs from the raw trace")
    return class_metrics(report, arm)


def verify(directory, evidence_pin, design_pin):
    source = decode_json(read_pinned(directory / "evidence.json", evidence_pin))
    design = decode_json(read_pinned(directory / "design.json", design_pin))
    mode = source["execution_mode"]
    if (
        source.get("status") != "PASS"
        or source.get("qualification", {}).get("status") != "PASS"
        or type(source.get("schema_version")) is not int
        or source["schema_version"] != 1
        or mode not in ("qualification", "measurement")
        or source["design_sha256"] != design_pin
    ):
        raise ValueError("expected an accepted, complete SMT evidence receipt")
    if file_digest(directory / "hardware.json") != source["hardware_sha256"]:
        raise ValueError("hardware manifest differs from the capture receipt")
    orders = configuration(design)
    frozen = decode_json(
        read_pinned(directory / "frozen.json", source["frozen_sha256"])
    )
    expected_frozen = {
        "orders": orders,
        "thresholds": {
            name: str(GUARDRAILS[name][1]) for name in ("throughput", "p99")
        },
        "min_tail_samples": MIN_TAIL_SAMPLES,
        "warmup_seconds": 10,
        "qualification_seed": design["seed_base"],
        "evaluation_seeds": list(
            range(
                design["seed_base"] + 1, design["seed_base"] + design["repetitions"] + 1
            )
        ),
    }
    if normalize(expected_frozen) != frozen:
        raise ValueError("frozen SMT schedule or thresholds differ from the design")
    schedule = list(expected_captures(design, orders, mode))
    if (
        type(source.get("completed_blocks")) is not int
        or source["completed_blocks"] != len(schedule) - 1
        or len(source["captures"]) != sum(map(len, schedule))
    ):
        raise ValueError("capture count differs from the complete frozen schedule")
    blocks = []
    entries = iter(source["captures"])
    for block in schedule:
        observations = {}
        for expected in block:
            arm = expected[1]
            observations[arm] = recheck_capture(
                directory, design, expected, next(entries)
            )
        blocks.append(observations)
    report = (
        normalize(evaluate(blocks[1:], design["starvation_budget_ns"]))
        if mode == "measurement"
        else {"status": "NOT_RUN"}
    )
    if report != source["statistical_evaluation"]:
        raise ValueError(
            "reconstructed SMT statistical decision differs from the archive"
        )
    return {
        "schema_version": 1,
        "status": "PASS",
        "verified_captures": len(source["captures"]),
        "measurement_blocks": len(blocks) - 1,
        "evidence_sha256": evidence_pin,
        "design_sha256": design_pin,
        "statistical_evaluation": report,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--evidence-sha256", required=True)
    parser.add_argument("--design-sha256", required=True)
    args = parser.parse_args()
    try:
        report = verify(args.directory, args.evidence_sha256, args.design_sha256)
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.error(str(error))
    print(json.dumps(report, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
