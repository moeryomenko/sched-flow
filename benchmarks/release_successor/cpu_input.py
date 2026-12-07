"""Bounded pinned audit of opt-in CPU parsed input and frozen contrasts.

This diagnostic authenticates neither execution, topology custody nor phases.
It does not establish effective graph uniqueness or release qualification.
"""

import hashlib
import json
import re

MAX_BYTES = 16 * 1024 * 1024


def inspect(
    ledger_bytes,
    ledger_sha256,
    capture_bytes,
    capture_sha256,
    *,
    adapter,
    native_blocks,
    controls,
    requested,
    max_offers,
    max_elements,
    max_window_ns,
    max_capture_bytes,
    max_ledger_bytes
):
    """Bind parsed CPU input to pinned ledger and frozen CPU checks.

    Callers independently authenticate both pins, the controls, the requested
    contrast, the frozen modules and all resource limits.
    """
    bounds = (
        max_offers,
        max_elements,
        max_window_ns,
        max_capture_bytes,
        max_ledger_bytes,
    )
    if (
        any(type(value) is not int or value <= 0 for value in bounds)
        or max_capture_bytes > MAX_BYTES
        or max_ledger_bytes > MAX_BYTES
    ):
        raise ValueError("invalid CPU diagnostic bounds")
    for data, pin, maximum in (
        (ledger_bytes, ledger_sha256, max_ledger_bytes),
        (capture_bytes, capture_sha256, max_capture_bytes),
    ):
        if (
            type(data) is not bytes
            or not 0 < len(data) <= maximum
            or type(pin) is not str
            or re.fullmatch(r"[0-9a-f]{64}", pin) is None
            or hashlib.sha256(data).hexdigest() != pin
        ):
            raise ValueError("CPU input pin or byte bound mismatch")
    try:
        trace = native_blocks.read_json(ledger_bytes, strict_numbers=True)
        raw = native_blocks.read_json(capture_bytes, strict_numbers=True)
        if (
            type(trace) is not dict
            or type(raw) is not dict
            or trace.get("workload") not in ("chase", "mixed", "affine-chase")
            or type(trace.get("offers")) is not list
            or not 0 < len(trace["offers"]) <= max_offers
            or type(trace.get("window_ns")) is not int
            or not 0 < trace["window_ns"] <= max_window_ns
            or type(trace.get("table_elements")) is not int
            or not 2 <= trace["table_elements"] <= max_elements
            or type(controls) is not dict
            or type(controls.get("pause_ns")) is not int
            or type(requested) is not dict
            or set(requested) != {"mode", "prefetch"}
        ):
            raise ValueError("invalid CPU diagnostic input")
        adapter["validate_ledger"](trace)
        expected = dict(
            format="cpu-input-v1",
            window_ns=trace["window_ns"],
            seed=trace["seed"],
            table_elements=trace["table_elements"],
            chains=trace["chains"],
            hops=trace["hops"],
            count=len(trace["offers"]),
            hold_after=len(trace["offers"]),
            pause_ns=controls["pause_ns"],
            offers=[
                dict(
                    id=row["id"],
                    offer_ns=row["offer_ns"],
                    kind=row["kind"],
                    positions=row["positions"],
                )
                for row in trace["offers"]
            ],
        )
        if json.dumps(
            raw.get("input_witness"), sort_keys=True, separators=(",", ":")
        ) != json.dumps(expected, sort_keys=True, separators=(",", ":")):
            raise ValueError("CPU parsed input witness mismatch")
        resources, status, effective = native_blocks.inspect_capture(
            trace["workload"], adapter, trace, raw, controls, requested
        )
        return dict(
            format="successor-cpu-input-diagnostic-v1",
            workload=trace["workload"],
            input_binding="producer-parsed-input-v1",
            resources=resources,
            status=status,
            policy=effective,
        )
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
    ) as error:
        raise ValueError("malformed CPU diagnostic") from error
