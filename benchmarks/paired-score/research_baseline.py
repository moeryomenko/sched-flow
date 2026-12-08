"""Generate a small counterbalanced native CPU research experiment."""

import argparse
from pathlib import Path
from types import SimpleNamespace

from research import CPU, digest, encode, file_digest, validate_plan, write_json


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--compiler-record", type=Path, required=True)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--producer-cpu", type=int)
    parser.add_argument(
        "--table-elements", type=int, default=CPU.DEFAULTS["table_elements"]
    )
    parser.add_argument("--sibling-load", action="store_true")
    parser.add_argument("--sibling-cpu", type=int)
    parser.add_argument(
        "--adaptive-prefetch",
        action="store_true",
        help="freeze a development-only next versus adaptive-next comparison",
    )
    parser.add_argument(
        "--seed-base",
        type=int,
        default=42000,
        help="first of 17 consecutive seeds, reserved exclusively for this cohort",
    )
    args = parser.parse_args()
    if not 0 <= args.seed_base <= (1 << 32) - 17:
        parser.error("--seed-base must leave room for all 17 unsigned seeds")
    if not 2 <= args.table_elements <= CPU.MAX_ELEMENTS:
        parser.error("--table-elements is outside the native replay bounds")
    if args.sibling_cpu is not None and not args.sibling_load:
        parser.error("--sibling-cpu requires --sibling-load")
    binary = args.binary.resolve(strict=True)
    compiler_record = args.compiler_record.resolve(strict=True)
    try:
        topology = CPU.topology(
            args.cpu, args.producer_cpu, args.sibling_cpu, args.sibling_load
        )
    except ValueError as error:
        parser.error(str(error))
    args.out.mkdir()
    geometry = CPU.DEFAULTS | {
        "workload": "mixed",
        "table_elements": args.table_elements,
    }
    if args.adaptive_prefetch:
        geometry.update(count=128, spacing_ns=1_500_000, window_ns=210_000_000)
    entries, ledgers = [], {}
    for index in range(17):
        seed = args.seed_base + index
        name = f"native-cpu-{index:02}"
        filename = f"{name}.ledger.json"
        raw = encode(CPU.generate(SimpleNamespace(**(geometry | {"seed": seed}))))
        (args.out / filename).write_bytes(raw)
        entries.append(
            {
                "id": name,
                "order": "candidate-first" if index % 2 == 0 else "fixed-first",
                "seed": seed,
                "ledger_sha256": digest(raw),
            }
        )
        ledgers[name] = filename

    count = geometry["count"]
    elements = geometry["table_elements"]
    table_size = (
        "fits-llc"
        if CPU.input_bytes(geometry) <= topology["llc"]["bytes"]
        else "exceeds-llc"
    )
    load = "sibling-ts" if args.sibling_load else "none"
    kinds = list(CPU.classes(geometry["workload"]))
    plan = {
        "format": "paired-score-plan-v1",
        "case": (
            "native-cpu-adaptive-prefetch"
            if args.adaptive_prefetch
            else "native-cpu-mixed"
        ),
        "load": "baseline",
        "adapter": "native-cpu",
        "classes": kinds,
        "offers_per_class": {kind: count // len(kinds) for kind in kinds},
        "window_ns": geometry["window_ns"],
        "settings": {
            "topology": topology,
            "controls": {
                "hold_after": count,
                "pause_cpu_until_ns": 0,
                "size": table_size,
            },
            "threads": {
                "runtime_owned": 0,
                "foreground": 1,
                "producer": 1,
                "external_sibling": int(args.sibling_load),
            },
            "work": {
                "cycle_edges_verified": elements,
                "table_bytes": elements * 4,
                "hops_per_chain": geometry["hops"],
                "chains_per_offer": geometry["chains"],
            },
            "invariant_modes": {
                "admission": "observe",
                "cache": "warm",
                "load": load,
                "isa": "avx2",
                "numerical": "split",
            },
        },
        "contrast": {
            "field": "prefetch",
            "fixed": "next" if args.adaptive_prefetch else "demand",
            "candidate": "adaptive-next" if args.adaptive_prefetch else "next",
        },
        "capacity_bytes": 64 * 1024**2,
        "drain_budget_ns": 50_000_000,
        "progress_budget_ns": {kind: 50_000_000 for kind in kinds},
        "objective": {"kind": "guardrails", "targets": []},
        "absolute": {},
        "primary": entries[1:],
        "reserve": [],
    }
    validate_plan(plan)
    plan_path = args.out / "plan.json"
    write_json(plan_path, plan)
    binary_digest = file_digest(binary)
    placement = [
        "--cpu",
        str(topology["foreground_cpu"]),
        "--producer-cpu",
        str(topology["producer_cpu"]),
    ]
    if args.sibling_load:
        placement.extend(
            ("--sibling-cpu", str(topology["sibling_cpu"]), "--load", load)
        )
    if table_size != "fits-llc":
        placement.extend(("--size", table_size))
    config = {
        "schema_version": 1,
        "experiment_id": (
            "native-cpu-phase-a-baseline"
            if (
                args.seed_base == 42000
                and not args.adaptive_prefetch
                and load == "none"
                and elements == CPU.DEFAULTS["table_elements"]
            )
            else f"{plan['case']}-{load}-{args.seed_base}"
        ),
        "plan": plan_path.name,
        "plan_sha256": file_digest(plan_path),
        "calibration": entries[0],
        "ledgers": ledgers,
        "build_record": {
            "path": str(compiler_record),
            "sha256": file_digest(compiler_record),
        },
        "arms": {
            role: {
                "path": str(binary),
                "sha256": binary_digest,
                "options": [*placement, "--prefetch", plan["contrast"][role]],
            }
            for role in ("fixed", "candidate")
        },
    }
    if args.adaptive_prefetch:
        config["research_profile"] = "adaptive-prefetch-v1"
    config_path = args.out / "config.json"
    write_json(config_path, config)
    print(file_digest(config_path))


if __name__ == "__main__":
    main()
