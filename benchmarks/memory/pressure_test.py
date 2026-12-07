#!/usr/bin/env python3
"""Smoke-check the installed-package pressure fixture."""
import json
import subprocess
import sys


BLOCK_BYTES = 128 * 1024
CEILING_BYTES = 8 * BLOCK_BYTES
REQUEST_COUNT = 12
TIMEOUT_SECONDS = 10
UNSUPPORTED_EXIT = 77


def require(condition, message):
    if not condition:
        raise ValueError(message)


def invoke(exe, mode):
    try:
        return subprocess.run(
            [exe, mode], capture_output=True, text=True, timeout=TIMEOUT_SECONDS
        )
    except subprocess.TimeoutExpired as exc:
        raise ValueError(f"{mode}: timed out after {TIMEOUT_SECONDS}s") from exc


def counter(obj, key, context):
    value = obj.get(key)
    require(
        type(value) is int and value >= 0,
        f"{context}.{key}: expected a nonnegative integer",
    )
    return value


def invalid_constant(value):
    raise ValueError(f"{value} is outside the JSON number grammar")


def validate(mode, stdout):
    try:
        result = json.loads(stdout, parse_constant=invalid_constant)
    except ValueError as exc:
        raise ValueError(f"{mode}: invalid JSON: {exc}") from exc
    require(isinstance(result, dict), f"{mode}: expected a JSON object")
    require(result.get("mode") == mode, f"{mode}.mode: unexpected value")
    require(result.get("data_valid") is True, f"{mode}.data_valid: expected true")

    def count(key):
        return counter(result, key, mode)

    require(
        count("requested_bytes") == REQUEST_COUNT * BLOCK_BYTES,
        f"{mode}.requested_bytes: wrong total",
    )
    successes, failures = count("successes"), count("failures")
    require(successes > 0, f"{mode}.successes: expected a successful allocation")
    require(successes + failures == REQUEST_COUNT, f"{mode}: wrong request count")
    require(
        count("ceiling_bytes") == CEILING_BYTES, f"{mode}.ceiling_bytes: wrong ceiling"
    )
    peak = count("peak_live_bytes")
    require(
        0 < peak <= CEILING_BYTES and peak % BLOCK_BYTES == 0,
        f"{mode}.peak_live_bytes: invalid peak",
    )
    before = count("live_before_purge_bytes")
    require(
        before <= min(peak, CEILING_BYTES // 2) and before % BLOCK_BYTES == 0,
        f"{mode}.live_before_purge_bytes: invalid guard accounting",
    )
    guards = before // BLOCK_BYTES
    # The first wave allocates four guards and four blocks to release.
    # The second wave attempts four refills while the guards are still live.
    require(
        any(
            0 <= successes - first <= 4
            and peak == max(first, guards + successes - first) * BLOCK_BYTES
            for first in range(guards, guards + 5)
        ),
        f"{mode}.peak_live_bytes: inconsistent with successes and guards",
    )
    require(count("final_live_bytes") == 0, f"{mode}.final_live_bytes: allocation leak")

    origins = result.get("allocation_provenance")
    require(
        isinstance(origins, dict) and set(origins) == {"slab", "extent", "system"},
        f"{mode}.allocation_provenance: expected slab, extent, and system",
    )
    total = sum(
        counter(origins, key, f"{mode}.allocation_provenance") for key in origins
    )
    require(total == successes, f"{mode}.allocation_provenance: wrong total")
    expected_origin = "system" if mode == "system" else "extent"
    require(
        origins[expected_origin] == successes,
        f"{mode}.allocation_provenance: expected {expected_origin} allocations",
    )

    require("pressure" in result, f"{mode}.pressure: missing field")
    pressure = result["pressure"]
    if mode == "system":
        require(pressure is None, "system.pressure: expected null")
        return

    require(isinstance(pressure, dict), "fixed.pressure: expected a reclaim object")
    inspected = counter(pressure, "inspected_pages", "fixed.pressure")
    advised = counter(pressure, "advised_pages", "fixed.pressure")
    require(inspected <= 512, "fixed.pressure.inspected_pages: exceeded budget")
    require(
        0 < advised <= inspected,
        "fixed.pressure.advised_pages: expected positive bounded advice",
    )
    require(pressure.get("failed") is False, "fixed.pressure.failed: expected false")
    require(
        pressure.get("deferred") is False, "fixed.pressure.deferred: expected false"
    )


def main(argv):
    if len(argv) != 2:
        print(f"usage: {argv[0]} FIXTURE", file=sys.stderr)
        return 2

    exe = argv[1]
    try:
        unsupported = False
        for mode in ("system", "fixed"):
            run = invoke(exe, mode)
            if (
                mode == "fixed"
                and run.returncode == UNSUPPORTED_EXIT
                and not sys.platform.startswith("linux")
            ):
                print(
                    f"SKIP: fixed reclaim unsupported: {run.stderr.strip()}",
                    file=sys.stderr,
                )
                unsupported = True
                continue
            require(
                run.returncode == 0,
                f"{mode}: exited {run.returncode}: {run.stderr.strip()}",
            )
            validate(mode, run.stdout)
        run = invoke(exe, "invalid")
        require(run.returncode == 2, f"invalid: expected exit 2, got {run.returncode}")
        return UNSUPPORTED_EXIT if unsupported else 0
    except (OSError, ValueError) as exc:
        print(exc, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
