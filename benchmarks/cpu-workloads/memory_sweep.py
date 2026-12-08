"""Generate a topology-aware deterministic memory experiment matrix."""

import argparse
import hashlib
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from hardware import discover


CHAINS = (1, 2, 4, 8, 16, 32)
CHASE_ACCESSES = 1_048_544
MODES = (
    "sequential-read",
    "sequential-write",
    "random-read",
    "gather",
    "scatter",
    "read-modify-write",
    "non-temporal-write",
)
MAXIMUM_BYTES = 2 * 1024**3
ARRAYS = {"gather": 3, "scatter": 2, "random-read": 2}


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def chase_access_budget(size):
    elements = size // 4
    granularity = max(CHAINS)
    full_cycle = (elements + granularity - 1) // granularity * granularity
    return max(CHASE_ACCESSES, full_cycle + granularity)


def matrix(hardware, cpu, limit, seed, *, include_prefetch=False):
    topology = {row["cpu"]: row for row in hardware["topology"]}
    if cpu not in topology:
        raise ValueError("CPU is outside discovered effective topology")
    cache_record = topology[cpu]["caches"]
    boundaries = sorted(
        {
            cache["bytes"]["value"]
            for cache in cache_record.get("value", [])
            if cache["type"].get("value") in ("Data", "Unified")
            and "value" in cache["bytes"]
        }
    )
    sizes = {4096, limit}
    for size in boundaries:
        sizes.update((size // 2, size, size * 2))
    sizes = sorted({size // 4 * 4 for size in sizes if 4096 <= size <= limit})
    cases = []
    for size in sizes:
        chase_cases = [
            {
                "kernel": "chase",
                "bytes": size,
                "seed": seed,
                "rounds": chase_access_budget(size) // chains,
                "chains": chains,
                "cpu": cpu,
            }
            for chains in CHAINS
        ]
        cases.extend(chase_cases)
        if include_prefetch:
            for case in chase_cases:
                cases.append(case | {"prefetch": "next"})
                if case["chains"] > 1:
                    cases.append(
                        case
                        | {
                            "prefetch": "lookahead",
                            "prefetch_distance": case["chains"] // 2,
                        }
                    )
        cases.extend(
            {
                "kernel": mode,
                "bytes": size // ARRAYS.get(mode, 1) // 4 * 4,
                "seed": seed,
                "rounds": 1,
                "chains": 1,
                "cpu": cpu,
            }
            for mode in MODES
            if size // ARRAYS.get(mode, 1) >= 4096
        )
    return {
        "schema_version": 1,
        "execution_mode": "qualification",
        "status": "NOT_RUN",
        "cache_boundaries_bytes": boundaries,
        "cache_topology": cache_record,
        "topology_sha256": hashlib.sha256(encode(hardware).encode()).hexdigest(),
        "cases": cases,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hardware", type=Path)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--max-bytes", type=int, default=128 * 1024**2)
    parser.add_argument("--seed", type=int, default=29)
    parser.add_argument("--include-prefetch", action="store_true")
    args = parser.parse_args()
    if not 4096 <= args.max_bytes <= MAXIMUM_BYTES or not 0 <= args.seed < 2**32:
        parser.error("working-set cap or seed is out of range")
    try:
        hardware = (
            json.loads(args.hardware.read_bytes()) if args.hardware else discover()
        )
        cpus = hardware["cpu_scope"]["effective_cpus"]["value"]
        cpu = min(cpus) if args.cpu is None else args.cpu
        plan = matrix(
            hardware,
            cpu,
            args.max_bytes,
            args.seed,
            include_prefetch=args.include_prefetch,
        )
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.error(str(error))
    print(encode(plan))


if __name__ == "__main__":
    main()
