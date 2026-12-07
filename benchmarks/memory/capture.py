#!/usr/bin/env python3
"""Capture a bounded system malloc fixture, not a release benchmark."""
import argparse
import hashlib
import json
import os
import platform
import subprocess
from pathlib import Path


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# Values mirror the specified matrix. "not-applicable" is reserved for
# scheduler-only dimensions in raw allocation workloads.
MATRIX = {
    "workload_kind": {"raw", "scheduler"},
    "producer_consumer": {"1:1", "N:1", "1:N", "N:N"},
    "remote_free_percent": {0, 25, 50, 75, 100},
    "workers": {1, 2, 4, 8, 16, 32},
    "lifetime": {"fixed", "mixed", "heavy-tailed"},
    "distribution": {"uniform", "bimodal", "skewed"},
    "smt": {"one-sibling", "both-siblings"},
    "ts_ves": {"100:0", "75:25", "50:50", "25:75", "0:100", "not-applicable"},
    "vector_isa": {"AVX2", "AVX-512", "not-applicable"},
    "working_set": {"L1", "L2", "LLC", "DRAM"},
    "pressure": {"normal", "constrained", "reclaim-active"},
    "load": {"continuous", "periodic", "burst-idle"},
    "worker_lifecycle": {"stable", "repeated-retirement"},
}


def validate_workload(workload):
    if not isinstance(workload, dict) or set(workload) != set(MATRIX) | {"size_bytes"}:
        raise ValueError("adapter config must contain exactly the matrix dimensions")
    size = workload["size_bytes"]
    if type(size) is not int or size < 16:
        raise ValueError("size_bytes must be an integer of at least 16")
    for key, allowed in MATRIX.items():
        value = workload[key]
        expected_type = int if key in {"remote_free_percent", "workers"} else str
        if type(value) is not expected_type or value not in allowed:
            raise ValueError(f"invalid {key}")
    if workload["workers"] == 1 and (
        workload["producer_consumer"] != "1:1"
        or workload["remote_free_percent"] != 0
        or workload["smt"] != "one-sibling"
    ):
        raise ValueError("one worker requires 1:1, local frees and one sibling")
    scheduler = workload["workload_kind"] == "scheduler"
    if scheduler != (workload["ts_ves"] != "not-applicable"):
        raise ValueError("TS/VES mix applies only to scheduler workloads")
    if scheduler != (workload["vector_isa"] != "not-applicable"):
        raise ValueError("vector ISA applies only to scheduler workloads")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument(
        "--adapter-config", type=Path, help="JSON dimensions for an external adapter"
    )
    parser.add_argument("--adapter-id", help="expected external adapter identity")
    parser.add_argument(
        "--expected-sha256", required=True, help="expected executable SHA-256"
    )
    parser.add_argument("--size", type=int, default=64)
    parser.add_argument("--batch", type=int, default=128)
    parser.add_argument("--rounds", type=int, default=100)
    parser.add_argument("--revision", required=True, help="full source commit SHA")
    parser.add_argument(
        "--build-description",
        required=True,
        help="compiler, flags, allocator and linking details",
    )
    args = parser.parse_args()
    if not (
        16 <= args.size <= 131072
        and 1 <= args.batch <= 4096
        and 1 <= args.rounds <= 10000
        and args.size * args.batch <= 67108864
    ):
        parser.error("workload exceeds supported bounds")
    if len(args.revision) != 40 or any(
        c not in "0123456789abcdef" for c in args.revision
    ):
        parser.error("revision must be a full lowercase commit SHA")
    if not args.build_description.strip():
        parser.error("build description must not be empty")
    binary = args.binary.resolve(strict=True)
    before = digest(binary)
    if (
        len(args.expected_sha256) != 64
        or any(c not in "0123456789abcdef" for c in args.expected_sha256)
        or before != args.expected_sha256
    ):
        parser.error("executable SHA-256 does not match expected value")
    if args.adapter_config:
        if not args.adapter_id or not args.adapter_id.strip():
            parser.error("external adapters require --adapter-id")
        workload = json.loads(args.adapter_config.read_text())
        try:
            validate_workload(workload)
        except ValueError as exc:
            parser.error(str(exc))
        proc = subprocess.run(
            [str(binary)],
            input=json.dumps(workload),
            check=True,
            text=True,
            capture_output=True,
            timeout=60,
        )
    else:
        if args.adapter_id:
            parser.error("--adapter-id requires --adapter-config")
        workload = {
            "size_bytes": args.size,
            "batch": args.batch,
            "rounds": args.rounds,
            "workers": 1,
            "remote_free_percent": 0,
            "lifetime": "fixed-batch",
            "distribution": "constant",
            "touch": "first-byte",
            "load": "continuous",
        }
        proc = subprocess.run(
            [str(binary), str(args.size), str(args.batch), str(args.rounds)],
            check=True,
            text=True,
            capture_output=True,
            timeout=60,
        )
    if digest(binary) != before:
        raise RuntimeError("benchmark executable changed during capture")
    result = json.loads(proc.stdout)
    if args.adapter_config:
        if (
            not isinstance(result, dict)
            or set(result) != {"adapter_id", "workload", "result"}
            or result["adapter_id"] != args.adapter_id
            or result["workload"] != workload
            or not isinstance(result["result"], dict)
        ):
            raise ValueError("adapter identity or workload mismatch")
        result = result["result"]
    elif (
        set(result) != {"operations", "elapsed_ns"}
        or type(result["operations"]) is not int
        or result["operations"] != args.batch * args.rounds
        or type(result["elapsed_ns"]) is not int
        or result["elapsed_ns"] <= 0
    ):
        raise ValueError("invalid benchmark result")
    print(
        json.dumps(
            {
                "schema": "sched-flow-memory-baseline-v1",
                "qualification": "development-only",
                "baseline": (
                    args.adapter_id if args.adapter_config else "raw-system-malloc"
                ),
                "revision": args.revision,
                "binary_sha256": before,
                "expected_binary_sha256": args.expected_sha256,
                "build_description": args.build_description,
                "workload": workload,
                "environment": {
                    "kernel": platform.release(),
                    "machine": platform.machine(),
                    "affinity": (
                        sorted(os.sched_getaffinity(0))
                        if hasattr(os, "sched_getaffinity")
                        else None
                    ),
                },
                "result": result,
            },
            sort_keys=True,
        )
    )


if __name__ == "__main__":
    main()
