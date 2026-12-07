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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--adapter-config", type=Path, help="JSON dimensions for an external adapter")
    parser.add_argument("--adapter-id", help="external adapter identity")
    parser.add_argument("--size", type=int, default=64)
    parser.add_argument("--batch", type=int, default=128)
    parser.add_argument("--rounds", type=int, default=100)
    parser.add_argument("--revision", required=True, help="full source commit SHA")
    parser.add_argument("--build-description", required=True,
                        help="compiler, flags, allocator and linking details")
    args = parser.parse_args()
    if not (16 <= args.size <= 131072 and 1 <= args.batch <= 4096 and
            1 <= args.rounds <= 10000 and args.size * args.batch <= 67108864):
        parser.error("workload exceeds supported bounds")
    if len(args.revision) != 40 or any(c not in "0123456789abcdef" for c in args.revision):
        parser.error("revision must be a full lowercase commit SHA")
    if not args.build_description.strip():
        parser.error("build description must not be empty")
    binary = args.binary.resolve(strict=True)
    before = digest(binary)
    if args.adapter_config:
        if not args.adapter_id or not args.adapter_id.strip():
            parser.error("external adapters require --adapter-id")
        workload = json.loads(args.adapter_config.read_text())
        required = {"size_bytes", "producer_consumer", "remote_free_percent", "workers",
                    "lifetime", "distribution", "smt", "ts_ves", "vector_isa",
                    "working_set", "pressure", "load", "worker_lifecycle"}
        if not isinstance(workload, dict) or set(workload) != required:
            parser.error("adapter config must contain all matrix dimensions")
        if any(not isinstance(value, (str, int)) or isinstance(value, bool) or
               (isinstance(value, str) and not value.strip()) for value in workload.values()):
            parser.error("matrix dimensions must be nonempty strings or integers")
        proc = subprocess.run([str(binary)], input=json.dumps(workload),
                              check=True, text=True, capture_output=True, timeout=60)
    else:
        if args.adapter_id:
            parser.error("--adapter-id requires --adapter-config")
        workload = {"size_bytes": args.size, "batch": args.batch,
                    "rounds": args.rounds, "workers": 1, "remote_free_percent": 0,
                    "lifetime": "fixed-batch", "distribution": "constant",
                    "touch": "first-byte", "load": "continuous"}
        proc = subprocess.run([str(binary), str(args.size), str(args.batch), str(args.rounds)],
                              check=True, text=True, capture_output=True, timeout=60)
    if digest(binary) != before:
        raise RuntimeError("benchmark executable changed during capture")
    result = json.loads(proc.stdout)
    if args.adapter_config:
        if (not isinstance(result, dict) or set(result) != {"adapter_id", "workload", "result"}
                or result["adapter_id"] != args.adapter_id or result["workload"] != workload
                or not isinstance(result["result"], dict)):
            raise ValueError("adapter identity or workload mismatch")
        result = result["result"]
    elif (set(result) != {"operations", "elapsed_ns"} or
            type(result["operations"]) is not int or
            result["operations"] != args.batch * args.rounds or
            type(result["elapsed_ns"]) is not int or result["elapsed_ns"] <= 0):
        raise ValueError("invalid benchmark result")
    print(json.dumps({
        "schema": "sched-flow-memory-baseline-v1", "qualification": "development-only",
        "baseline": args.adapter_id if args.adapter_config else "raw-system-malloc", "revision": args.revision,
        "binary_sha256": before, "build_description": args.build_description,
        "workload": workload,
        "environment": {"kernel": platform.release(), "machine": platform.machine(),
                        "affinity": sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else None},
        "result": result,
    }, sort_keys=True))


if __name__ == "__main__":
    main()
