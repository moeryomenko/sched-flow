"""Plan staged capacity-controller comparisons and audit demand satisfaction."""

import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import sys

BENCHMARKS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCHMARKS))
sys.path.insert(0, str(BENCHMARKS / "cpu-workloads"))
from hardware import discover
from saturated_smt_matrix import core_key, placements

WORKER_COUNTS = (1, 2, 4, 8, 16, 32)
RATIOS = (0, 25, 50, 75, 100)
OBJECT_BYTES = (16, 64, 256, 1024, 4096, 16384, 65536, 262144, 1048576)
LIFETIMES = ("short", "mixed", "heavy-tailed")


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def effective_placement(hardware):
    allowed = set(hardware["cpu_scope"]["effective_cpus"].get("value", ()))
    topology = {
        row["cpu"]: row for row in hardware["topology"] if row["cpu"] in allowed
    }
    if not allowed or topology.keys() != allowed:
        raise ValueError("effective CPU topology is unavailable")
    cores = {}
    physical_first = True
    for cpu, observed in sorted(topology.items()):
        group = core_key(observed)
        physical_first &= group is not None
        cores.setdefault(group if group is not None else (None, cpu), []).append(cpu)
    cpu_order = [group[0] for group in cores.values()]
    cpu_order.extend(cpu for group in cores.values() for cpu in group[1:])
    placement = placements(hardware, cpu_order[0])
    return (
        cpu_order,
        placement,
        "physical-core-first" if physical_first else "effective-cpu-order",
    )


def worker_core_groups(hardware, cpus):
    topology = {row["cpu"]: row for row in hardware["topology"]}
    groups = {}
    result = []
    for cpu in cpus:
        key = core_key(topology[cpu])
        result.append(None if key is None else groups.setdefault(key, len(groups)))
    return result


def plan(hardware, seed):
    if type(seed) is not int or not 0 <= seed < 2**32:
        raise ValueError("seed must fit in an unsigned 32-bit integer")
    cpu_order, topology, default_placement = effective_placement(hardware)
    base = {
        "workers": 4,
        "remote_free_percent": 0,
        "ves_percent": 50,
        "object_bytes": 256,
        "lifetime": "short",
        "live_objects_per_worker": 8,
        "phase_transition": "none",
    }
    scenarios = []

    def add(stage, change, *, placement=default_placement, cpus=None, unavailable=None):
        geometry = base | change
        workers = geometry["workers"]
        if cpus is None and unavailable is None:
            cpus = [cpu_order[index % len(cpu_order)] for index in range(workers)]
        scenarios.append(
            {
                **geometry,
                "stage": stage,
                "id": f"{stage}-{len(scenarios):02}",
                "seed": seed,
                "policies": ["fixed", "adaptive"],
                "placement": placement,
                "worker_cpus": cpus,
                "oversubscribed": cpus is not None and len(set(cpus)) < len(cpus),
                "maximum_live_payload_bytes": (
                    workers
                    * geometry["object_bytes"]
                    * geometry["live_objects_per_worker"]
                ),
                "status": "UNSUPPORTED" if unavailable else "NOT_RUN",
                **({"reason": unavailable} if unavailable else {}),
            }
        )

    for workers in WORKER_COUNTS:
        add("worker-count", {"workers": workers})
    for ratio in RATIOS:
        add("remote-free", {"remote_free_percent": ratio})
        add("class-mix", {"ves_percent": ratio})
    for size in OBJECT_BYTES:
        add("object-size", {"object_bytes": size})
    for lifetime in LIFETIMES:
        add("lifetime", {"lifetime": lifetime})
    for placement in ("sibling", "separate-core"):
        peer = topology[placement]
        add(
            "placement",
            {"workers": 2, "remote_free_percent": 50},
            placement=placement,
            cpus=[cpu_order[0], peer] if peer is not None else None,
            unavailable=None if peer is not None else "verified-placement-unavailable",
        )
    for transition in ("budget-reduction", "budget-recovery", "worker-retirement"):
        add(
            "phase-transition",
            {"phase_transition": transition, "remote_free_percent": 50},
        )
    return {
        "schema_version": 1,
        "status": "NOT_RUN",
        "hardware_sha256": hashlib.sha256(encode(hardware).encode()).hexdigest(),
        "cases": scenarios,
    }


def demand_fairness(rows):
    seen = set()
    eligible = []
    inactive = zero_demand = 0
    for row in rows:
        slot, generation, demand, satisfied = (
            row[key]
            for key in ("slot", "generation", "eligible_bytes", "satisfied_bytes")
        )
        active = row["active"]
        if (
            type(active) is not bool
            or any(
                type(value) is not int
                for value in (slot, generation, demand, satisfied)
            )
            or min(slot, generation, demand, satisfied) < 0
            or satisfied > demand
            or (not active and demand != 0)
            or (slot, generation) in seen
        ):
            raise ValueError("invalid or duplicate slot demand evidence")
        seen.add((slot, generation))
        if not active:
            inactive += 1
        elif not demand:
            zero_demand += 1
        else:
            eligible.append(Fraction(satisfied, demand))
    squared = sum(value * value for value in eligible)
    return {
        "eligible_slots": len(eligible),
        "inactive_slots": inactive,
        "zero_demand_slots": zero_demand,
        "jain": (
            float(sum(eligible) ** 2 / (len(eligible) * squared)) if squared else None
        ),
        "status": "available" if squared else "unavailable",
        **(
            {"reason": "zero-satisfaction" if eligible else "no-eligible-demand"}
            if not squared
            else {}
        ),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hardware", type=Path)
    parser.add_argument("--seed", type=int, default=29)
    args = parser.parse_args()
    try:
        hardware = (
            json.loads(args.hardware.read_bytes()) if args.hardware else discover()
        )
        print(encode(plan(hardware, args.seed)))
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
