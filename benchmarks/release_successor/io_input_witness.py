"""Shared bounded parser-witness verification for frozen I/O adapters."""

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
        raise ValueError(f"I/O {name} pin or size mismatch")


def parse(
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
    kind,
):
    """Return bounded, pinned parsed objects after exact typed witness binding."""
    if (
        type(max_ledger_bytes) is not int
        or max_ledger_bytes > MAX_LEDGER_BYTES
        or type(max_capture_bytes) is not int
        or max_capture_bytes > MAX_CAPTURE_BYTES
    ):
        raise ValueError("I/O input bounds exceed diagnostic limits")
    _pinned(ledger_bytes, ledger_sha256, max_ledger_bytes, "ledger")
    _pinned(capture_bytes, capture_sha256, max_capture_bytes, "capture")
    if (
        kind not in ("file", "tcp")
        or type(max_offers) is not int
        or max_offers <= 0
        or type(max_window_ns) is not int
        or max_window_ns <= 0
    ):
        raise ValueError("invalid I/O scope or bounds")
    try:
        trace = native_blocks.read_json(ledger_bytes, strict_numbers=True)
        adapter["validate_ledger"](trace)
        if (
            trace["kind"] != kind
            or len(trace["offers"]) > max_offers
            or trace["window_ns"] > max_window_ns
        ):
            raise ValueError("I/O ledger geometry mismatch")
        capture = native_blocks.read_json(capture_bytes, strict_numbers=True)
        if type(capture) is not dict:
            raise ValueError("invalid I/O capture object")
        expected = dict(
            format=kind + "-input-v1",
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
        if kind == "file":
            expected["source_recipe"] = "file-affine-f32-v1"
        else:
            expected["frame_recipe"] = "tcp-frame-257-v1"
        if json.dumps(
            capture.get("input_witness"), sort_keys=True, separators=(",", ":")
        ) != json.dumps(expected, sort_keys=True, separators=(",", ":")):
            raise ValueError("I/O parsed input witness mismatch")
        return trace, capture
    except (KeyError, TypeError, json.JSONDecodeError) as error:
        raise ValueError("malformed I/O input or capture") from error
