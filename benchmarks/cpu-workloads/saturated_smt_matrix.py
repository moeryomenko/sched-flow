"""Generate deterministic, topology-bound SMT interference case descriptors."""

import argparse
import hashlib
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from hardware import discover


WORKLOADS = (
    "scalar-integer",
    "avx2-fma",
    "avx512-fma",
    "pointer-chase",
    "vector-stream",
    "mixed",
    "idle",
)
POLICIES = ("fixed1", "fixed2", "adaptive")


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def core_key(cpu):
    package, core = (cpu[name].get("value") for name in ("package_id", "core_id"))
    if type(package) is int and type(core) is int:
        return package, core
    return None


def placements(hardware, primary):
    permitted = set(hardware["cpu_scope"]["effective_cpus"]["value"])
    topology = {
        row["cpu"]: row for row in hardware["topology"] if row["cpu"] in permitted
    }
    if primary not in topology:
        raise ValueError("primary CPU is outside effective topology")
    origin = topology[primary]
    siblings = set(origin["siblings"].get("value", ())) & permitted
    origin_key = core_key(origin)
    sibling = next(
        (
            cpu
            for cpu in sorted(siblings - {primary})
            if cpu in topology
            and primary in topology[cpu]["siblings"].get("value", ())
            and origin_key is not None
            and core_key(topology[cpu]) == origin_key
        ),
        None,
    )
    separate = next(
        (
            cpu
            for cpu in sorted(topology.keys() - {primary} - siblings)
            if origin_key is not None
            and core_key(topology[cpu]) is not None
            and core_key(topology[cpu]) != origin_key
            and primary not in topology[cpu]["siblings"].get("value", ())
        ),
        None,
    )
    return {"isolated": None, "sibling": sibling, "separate-core": separate}


def plan(hardware, primary, seed):
    geometry = placements(hardware, primary)
    cases = []
    for left in WORKLOADS[:-1]:
        for right in WORKLOADS:
            for placement, peer in geometry.items():
                for policy in POLICIES:
                    supported = placement == "isolated" or peer is not None
                    cases.append(
                        {
                            "left": left,
                            "right": right,
                            "placement": placement,
                            "primary_cpu": primary,
                            "peer_cpu": peer,
                            "policy": policy,
                            "seed": seed,
                            "status": "NOT_RUN" if supported else "UNSUPPORTED",
                            **(
                                {}
                                if supported
                                else {"reason": "verified-placement-unavailable"}
                            ),
                        }
                    )
    return {
        "schema_version": 1,
        "hardware_sha256": hashlib.sha256(encode(hardware).encode()).hexdigest(),
        "cases": cases,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hardware", type=Path)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--seed", type=int, default=29)
    args = parser.parse_args()
    if not 0 <= args.seed < 2**32:
        parser.error("seed must fit in an unsigned 32-bit integer")
    try:
        hardware = (
            json.loads(args.hardware.read_bytes()) if args.hardware else discover()
        )
        permitted = hardware["cpu_scope"]["effective_cpus"]["value"]
        primary = min(permitted) if args.cpu is None else args.cpu
        result = plan(hardware, primary, args.seed)
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.error(str(error))
    print(encode(result))


if __name__ == "__main__":
    main()
