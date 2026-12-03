"""Generate or replay a development-only native affine scan ledger."""

import argparse
import hashlib
import json
import random
import subprocess
from pathlib import Path

from evaluate import read_json

MAX_OFFERS = 4096
MAX_ELEMENTS = 4096  # One registered affine segment.
MAX_WINDOW_NS = 5_000_000_000
MAX_BUFFER_ELEMENTS = 16 * 1024**2


def generate(
    seed=19,
    count=16,
    spacing_ns=2_000_000,
    window_ns=60_000_000,
    *,
    deadline_ns=3_000_000,
    elements=4096,
    buffer_elements=65536,
):
    """Generate an absolute open-loop schedule independently of the runner."""
    if not (
        0 <= seed < 2**32
        and 1 <= count <= MAX_OFFERS
        and 0 <= spacing_ns <= MAX_WINDOW_NS
        and (count - 1) * spacing_ns < window_ns <= MAX_WINDOW_NS
        and 0 < deadline_ns <= MAX_WINDOW_NS
        and 1 <= elements <= min(MAX_ELEMENTS, buffer_elements)
        and buffer_elements <= MAX_BUFFER_ELEMENTS
    ):
        raise ValueError("invalid native scan fixture bounds")
    rng = random.Random(seed)
    starts = buffer_elements - elements + 1
    return {
        "version": 1,
        "split": "native-scan-dev",
        "repeat": 0,
        "seed": seed,
        "window_ns": window_ns,
        "elements": elements,
        "buffer_elements": buffer_elements,
        "offers": [
            {
                "id": index,
                "kind": "scan",
                "offer_ns": index * spacing_ns,
                "deadline_ns": index * spacing_ns + deadline_ns,
                "start_index": int(rng.random() * starts),
            }
            for index in range(count)
        ],
    }


def native_input(trace):
    """Validate the ledger before sending exact work and offsets to C++."""
    if (trace["version"], trace["split"], trace["repeat"]) != (1, "native-scan-dev", 0):
        raise ValueError("expected a version 1 development scan ledger")
    window, seed, elements, buffer_elements = (
        trace[key] for key in ("window_ns", "seed", "elements", "buffer_elements")
    )
    offers = trace["offers"]
    if not (
        all(type(value) is int for value in (window, seed, elements, buffer_elements))
        and 0 < window <= MAX_WINDOW_NS
        and 0 <= seed < 2**32
        and 1 <= elements <= min(MAX_ELEMENTS, buffer_elements)
        and buffer_elements <= MAX_BUFFER_ELEMENTS
        and isinstance(offers, list)
        and 1 <= len(offers) <= MAX_OFFERS
    ):
        raise ValueError("invalid native scan fixture bounds")
    rows = [f"{window} {seed} {elements} {buffer_elements} {len(offers)}"]
    previous = -1
    for index, offer in enumerate(offers):
        job_id, arrival, deadline, offset = (
            offer[key] for key in ("id", "offer_ns", "deadline_ns", "start_index")
        )
        if not (
            all(type(value) is int for value in (job_id, arrival, deadline, offset))
            and job_id == index
            and offer["kind"] == "scan"
            and 0 <= arrival < window
            and arrival >= previous
            and 0 < deadline - arrival <= MAX_WINDOW_NS
            and 0 <= offset <= buffer_elements - elements
        ):
            raise ValueError(f"invalid native scan offer at row {index}")
        rows.append(f"{job_id} {arrival} {offset}")
        previous = arrival
    return "\n".join(rows) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    fixture = commands.add_parser("generate")
    defaults = {
        "seed": 19,
        "count": 16,
        "spacing_ns": 2_000_000,
        "window_ns": 60_000_000,
        "deadline_ns": 3_000_000,
        "elements": 4096,
        "buffer_elements": 65536,
    }
    for name, value in defaults.items():
        fixture.add_argument("--" + name.replace("_", "-"), type=int, default=value)
    replay = commands.add_parser("replay")
    replay.add_argument("trace", type=Path)
    replay.add_argument("binary", type=Path)
    replay.add_argument("--cpu", type=int, required=True)
    replay.add_argument("--defer-trace-drain", action="store_true")
    args = parser.parse_args()
    try:
        if args.command == "generate":
            result = generate(**{name: getattr(args, name) for name in defaults})
        else:
            trace_bytes = args.trace.read_bytes()
            command = [str(args.binary.resolve()), str(args.cpu)]
            if args.defer_trace_drain:
                command.append("--defer-trace-drain")
            capture = subprocess.run(
                command,
                input=native_input(read_json(trace_bytes)),
                text=True,
                stdout=subprocess.PIPE,
                timeout=15,
                check=True,
            )
            result = read_json(capture.stdout)
            result["trace_sha256"] = hashlib.sha256(trace_bytes).hexdigest()
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        parser.error(str(error))
    print(json.dumps(result, separators=(",", ":")))


if __name__ == "__main__":
    main()
