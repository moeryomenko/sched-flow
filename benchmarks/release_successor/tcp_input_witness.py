"""Pinned parser-input diagnostics for the ordinary TCP development producer.

This records the producer's parsed input and frozen adapter audit, not network
isolation, execution identity, independent custody or release qualification.
"""

import hashlib
import json
import re


MAX_LEDGER_BYTES = 1024 * 1024
MAX_CAPTURE_BYTES = 16 * 1024 * 1024


def _pinned(raw, pin, maximum, name):
    if (
        type(maximum) is not int
        or maximum <= 0
        or type(raw) is not bytes
        or not 0 < len(raw) <= maximum
        or type(pin) is not str
        or re.fullmatch(r"[0-9a-f]{64}", pin) is None
        or hashlib.sha256(raw).hexdigest() != pin
    ):
        raise ValueError(f"TCP {name} pin or size mismatch")


def inspect(
    ledger_bytes,
    ledger_sha256,
    capture_bytes,
    capture_sha256,
    *,
    max_ledger_bytes,
    max_capture_bytes,
    max_offers,
    max_window_ns,
    adapter,
    native_blocks,
    cpu,
    arm,
):
    """Reconcile a pinned ledger, parsed-input witness and native capture.

    adapter is independently trusted frozen TCP adapter code (a runpy mapping),
    and native_blocks is the independently trusted frozen audit module. The
    exact ledger and capture pins, CPU, arm and bounds are caller authenticated.
    Only parsed inputs and reported native observations are checked.
    """
    if (
        type(max_ledger_bytes) is not int
        or max_ledger_bytes > MAX_LEDGER_BYTES
        or type(max_capture_bytes) is not int
        or max_capture_bytes > MAX_CAPTURE_BYTES
    ):
        raise ValueError("TCP input bounds exceed diagnostic limits")
    _pinned(ledger_bytes, ledger_sha256, max_ledger_bytes, "ledger")
    _pinned(capture_bytes, capture_sha256, max_capture_bytes, "capture")
    if (
        type(max_offers) is not int
        or max_offers <= 0
        or type(max_window_ns) is not int
        or max_window_ns <= 0
        or type(cpu) is not int
        or cpu < 0
        or arm not in ("one-shot", "multishot")
    ):
        raise ValueError("invalid TCP scope or bounds")
    try:
        trace = native_blocks.read_json(ledger_bytes, strict_numbers=True)
        adapter["validate_ledger"](trace)
        if (
            trace["kind"] != "tcp"
            or len(trace["offers"]) > max_offers
            or trace["window_ns"] > max_window_ns
        ):
            raise ValueError("TCP ledger geometry mismatch")
        capture = native_blocks.read_json(capture_bytes, strict_numbers=True)
        if type(capture) is not dict:
            raise ValueError("invalid TCP capture object")
        expected = dict(
            format="tcp-input-v1",
            frame_recipe="tcp-frame-257-v1",
            window_ns=trace["window_ns"],
            seed=trace["seed"],
            count=len(trace["offers"]),
            offers=[
                dict(
                    id=row["id"],
                    offer_ns=row["offer_ns"],
                    deadline_ns=row["deadline_ns"],
                )
                for row in trace["offers"]
            ],
        )
        if json.dumps(
            capture.get("input_witness"), sort_keys=True, separators=(",", ":")
        ) != json.dumps(expected, sort_keys=True, separators=(",", ":")):
            raise ValueError("TCP parsed input witness mismatch")
        resources, status, effective = native_blocks.inspect_capture(
            "tcp", adapter, trace, capture, {"cpu": cpu}, dict(mode=arm, prefetch=None)
        )
        return dict(
            format="successor-tcp-input-diagnostic-v1",
            input_binding="producer-parsed-input-v1",
            requested_arm=arm,
            status=status,
            effective=effective,
            resources=resources,
        )
    except (KeyError, TypeError, json.JSONDecodeError) as error:
        raise ValueError("malformed TCP input or capture") from error
