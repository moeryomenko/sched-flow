"""Generate a bounded, reproducible open-loop offer trace."""

import argparse
import json
import random

PHASE_NS = 500_000_000
SCAN_BYTES = 16_384
SCAN_BUFFER_BYTES = 8 * 1024**2
CHASE_WORDS = 2**18
CHASE_STEPS = 8_192
SPLITS = {
    "calibration": (101, (250, 4_000, 4_000)),
    "evaluation": (701, (500, 6_000, 6_000)),
}


def generate(split, repeat):
    """Return one immutable-by-convention input ledger for the paired replays."""
    first_seed, rates = SPLITS[split]
    seed = first_seed + repeat
    random_input = random.Random(seed)
    offers = []
    for phase, rate in enumerate(rates):
        for index in range(rate // 2):
            offered_at = phase * PHASE_NS + index * 2 * PHASE_NS // rate
            # random() has a documented reproducibility guarantee for a
            # compatible seed; randrange implementation details can change.
            scan = random_input.random() < 0.25
            starts = SCAN_BUFFER_BYTES - SCAN_BYTES + 1 if scan else CHASE_WORDS
            offers.append(
                {
                    "id": len(offers),
                    "kind": "scan" if scan else "chase",
                    "offer_ns": offered_at,
                    "deadline_ns": offered_at + (3_000_000 if scan else 8_000_000),
                    "start_index": int(random_input.random() * starts),
                }
            )
    return {
        "version": 1,
        "split": split,
        "repeat": repeat,
        "seed": seed,
        "window_ns": len(rates) * PHASE_NS,
        "offers": offers,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("split", choices=SPLITS)
    parser.add_argument("repeat", type=int, choices=range(3))
    args = parser.parse_args()
    print(json.dumps(generate(args.split, args.repeat), separators=(",", ":")))


if __name__ == "__main__":
    main()
