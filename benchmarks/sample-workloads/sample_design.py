"""Plan bounded fresh-process blocks for one fixed/candidate repeat per arm."""

import argparse
import json


P99_FLOOR = 10_000
PAIRS = 5
LOADS = ("nominal", "near-knee", "overload")
MAX_BLOCKS = 12_500
MAX_RECORD_BYTES = 2 * 1024**2  # One whole native capture, never a pair.

# Spacings are development input geometries. Only future independent
# calibration may establish where the actual operating points are.
SPACING = {
    "scan": (800_000, 200_000, 40_000),
    "chase": (800_000, 200_000, 40_000),
    "affine-chase": (800_000, 200_000, 40_000),
    "mixed": (800_000, 200_000, 40_000),
    "file": (2_000_000, 500_000, 100_000),
    "tcp": (2_000_000, 500_000, 100_000),
    "cancel": (20_000_000, 12_000_000, 9_000_000),
    "memory": (3_000_000, 1_500_000, 750_000),
    "shutdown": (3_000_000, 1_500_000, 750_000),
}

# Lower design allowances (completed / settled observations per full
# block, never admitted/offered counts). They are hypotheses, not evidence.
# Allowance varies with load for open-loop work; fixture-specific ownership
# limits also constrain what is attainable even without scheduler loss.
QUOTAS = {
    "scan": {"scan": (128, 64, 16)},
    "chase": {"ves": (96, 48, 12)},
    "affine-chase": {kind: (48, 24, 6) for kind in ("affine", "ves", "background")},
    "mixed": {kind: (64, 32, 8) for kind in ("ts", "ves")},
    "file": {"file": (24, 12, 3)},
    "tcp": {"tcp": (48, 24, 12)},
    "cancel": {
        kind: (2, 2, 2) for kind in ("idle", "queued", "committed", "background")
    },
    "memory": {
        "fill/demand": (6, 6, 6),
        "replace/demand": (2, 2, 2),
        "replace/return": (2, 2, 2),
        "release/return": (6, 6, 6),
    },
    # One held pre-seal task can complete. One quiescence observation
    # comes from a distinct lifecycle, irrespective of how many offers ran.
    "shutdown": {"open/work": (1, 1, 1), "quiescence": (1, 1, 1)},
}
COUNTS = {
    "scan": 256,
    "chase": 240,
    "affine-chase": 240,
    "mixed": 240,
    "file": 64,
    "tcp": 64,
    "cancel": 18,
    "memory": 18,
    "shutdown": 24,
}
PRESSURE = ("cancel", "memory", "shutdown")
NON_POPULATIONS = {
    "cancel": {"native-cancel-ack": "The installed public API does not timestamp it."},
    "shutdown": {
        "sealed/work": "Admission is closed; rejection is counted, with no completion population.",
        "overlap/work": "Boundary straddlers are classified and reported separately.",
    },
}


def geometry(fixture, load, cache, working_set):
    load_index = LOADS.index(load)
    spacing = SPACING[fixture][load_index]
    count = COUNTS[fixture]
    if fixture in PRESSURE:
        window = (9 if fixture == "cancel" else count) * spacing
    else:
        window = count * spacing + 5_000_000
    quotas = {name: values[load_index] for name, values in QUOTAS[fixture].items()}
    # 25% margin over the p99 floor, applied to each class separately.
    blocks = max((12_500 + quota - 1) // quota for quota in quotas.values())
    block_bytes = 128 * 1024 if fixture in PRESSURE else MAX_RECORD_BYTES
    arm_seconds = 14_400 if working_set == "exceeds-llc" else 7_200
    return {
        "fixture": fixture,
        "load": load,
        "cache": cache,
        "working_set": working_set,
        "offers_per_block": count,
        "spacing_ns": spacing,
        "cutoff_ns": window,
        "pairs": PAIRS,
        "blocks_per_arm": blocks,
        # Backstop includes setup, replay, drain, verification and capture.
        # This is an upper bound, not an estimate of required lab reservation.
        "block_wall_timeout_s": 30,
        "max_arm_wall_s": arm_seconds,
        "max_arm_observation_ns": blocks * window,
        "max_record_bytes": block_bytes,
        "max_paired_capture_bytes": 2 * blocks * block_bytes,
        "populations": {
            name: {"per_block_allowance": quota, "expected_per_arm": quota * blocks}
            for name, quota in quotas.items()
        }
        | {
            name: {"status": "inapplicable", "reason": reason}
            for name, reason in NON_POPULATIONS.get(fixture, {}).items()
        },
    }


def designs():
    result = {}
    cases = {
        "sequential-scan": ("scan",),
        "dependent-chase": ("chase", "affine-chase"),
        "mixed-ts-ves": ("mixed",),
        "saturated-smt": (),
        "file-pipeline": ("file",),
        "persistent-receive": ("tcp",),
        "cancellation-storm": ("cancel",),
        "memory-pressure": ("memory",),
        "shutdown-under-load": ("shutdown",),
    }
    for case, fixtures in cases.items():
        if not fixtures:
            result[case] = {
                "status": "unsupported",
                "reason": "Integrated pairing and explicit throughput profile are unavailable.",
            }
            continue
        geometries = []
        for fixture in fixtures:
            variants = (
                (
                    (cache, size)
                    for cache in ("cold", "warm")
                    for size in ("fits-llc", "exceeds-llc")
                )
                if fixture in ("scan", "chase", "affine-chase")
                else (("warm", "fits-llc"),)
                if fixture == "mixed"
                else ((None, None),)
            )
            for cache, size in variants:
                geometries.extend(
                    geometry(fixture, load, cache, size) for load in LOADS
                )
        result[case] = {
            "status": "planned-unqualified",
            "geometries": geometries,
        }
    result["file-pipeline"]["contrast_disposition"] = (
        "Buffered memfd is implemented; the existing fixed/repeat mode is A/A."
    )
    result["cancellation-storm"]["contrast_disposition"] = (
        "Development effects and stop phases are observable; no alternate policy is selected here."
    )
    result["memory-pressure"]["contrast_disposition"] = (
        "Private mapping and root account ramp only; no controller or isolated reclaim evidence."
    )
    result["shutdown-under-load"]["contrast_disposition"] = (
        "Development drain fixture only; no alternate policy is selected here."
    )
    return result


def block_seeds(master, pair, count):
    if not (
        type(master) is type(pair) is type(count) is int
        and 0 <= master < 2**32
        and 0 <= pair < 2**32 // MAX_BLOCKS
        and 1 <= count <= MAX_BLOCKS
    ):
        raise ValueError("invalid bounded block seed coordinates")
    # Odd multiplier gives a permutation mod 2**32, with disjoint pair
    # ordinal intervals. Reuse exactly the same stream in the other arm.
    return (
        (master + 2_654_435_761 * (pair * MAX_BLOCKS + block)) % 2**32
        for block in range(count)
    )


def validate():
    for case in designs().values():
        for entry in case.get("geometries", ()):
            fixture = entry["fixture"]
            count = entry["offers_per_block"]
            blocks = entry["blocks_per_arm"]
            if not 0 < blocks <= MAX_BLOCKS:
                raise ValueError(f"{fixture}: block bound")
            if entry["max_arm_observation_ns"] > entry["max_arm_wall_s"] * 10**9:
                raise ValueError(f"{fixture}: observation time exceeds arm budget")
            possible = {
                "cancel": {"idle": 3, "queued": 3, "committed": 3, "background": 3},
                "memory": {
                    "fill/demand": 6,
                    "replace/demand": 2,
                    "replace/return": 2,
                    "release/return": 6,
                },
                "shutdown": {"open/work": 1, "quiescence": 1},
            }.get(
                fixture,
                {name: count // len(QUOTAS[fixture]) for name in QUOTAS[fixture]},
            )
            for name, limit in possible.items():
                population = entry["populations"][name]
                if not (
                    0 < population["per_block_allowance"] <= limit
                    and population["expected_per_arm"] >= P99_FLOOR
                ):
                    raise ValueError(f"{fixture}/{name}: unattainable design allowance")


def main():
    argparse.ArgumentParser(description=__doc__).parse_args()
    validate()
    print(
        json.dumps(
            {"format": 1, "qualification": "unmeasured", "cases": designs()}, indent=2
        )
    )


if __name__ == "__main__":
    main()
