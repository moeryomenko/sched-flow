"""Bounded scan projection and frozen audit without capture-input authority.

The optional producer witness records parsed input, but cannot prove execution
identity or custody. This module does not qualify or authorize a run.
"""

import hashlib
import json
import re


def project(trace, *, ledger, max_offers, max_window_ns, max_payload_bytes):
    """Project executed scan work, excluding label-only seed and score deadlines.

    ledger is the independently trusted frozen scan_ledger module. The seed is
    reduced to the bits consumed by the producer's binary32 source recipe.
    Caller authenticates the trace, geometry and independent resource bounds.
    """
    if any(
        type(n) is not int or n <= 0
        for n in (max_offers, max_window_ns, max_payload_bytes)
    ):
        raise ValueError("invalid scan bounds")
    try:
        ledger.validate_ledger(trace)
        offers = trace["offers"]
        payload = 4 * (trace["buffer_elements"] + len(offers) * trace["elements"])
        if (
            len(offers) > max_offers
            or trace["window_ns"] > max_window_ns
            or payload > max_payload_bytes
        ):
            raise ValueError("scan geometry exceeds independent bounds")
        mask = (1 << (24 if trace["buffer_elements"] <= 0x1000000 else 25)) - 1
        return dict(
            format="successor-scan-effective-v1",
            window_ns=trace["window_ns"],
            elements=trace["elements"],
            buffer_elements=trace["buffer_elements"],
            source_offset=trace["seed"] & mask,
            offers=[
                dict(offer_ns=row["offer_ns"], start_index=row["start_index"])
                for row in offers
            ],
        )
    except (KeyError, TypeError) as error:
        raise ValueError("invalid scan input") from error


def inspect(
    trace,
    capture_bytes,
    expected_sha256,
    *,
    ledger,
    native_blocks,
    controls,
    arm,
    max_offers,
    max_window_ns,
    max_payload_bytes,
    max_capture_bytes
):
    """Audit a pinned synthetic/development capture via frozen scan checks.

    native_blocks is independently authenticated frozen code. This audit does
    does not check the optional input witness. Caller separately establishes
    execution binding and authority.
    """
    effective_work = project(
        trace,
        ledger=ledger,
        max_offers=max_offers,
        max_window_ns=max_window_ns,
        max_payload_bytes=max_payload_bytes,
    )
    if (
        type(max_capture_bytes) is not int
        or max_capture_bytes <= 0
        or type(capture_bytes) is not bytes
        or not 0 < len(capture_bytes) <= max_capture_bytes
        or type(expected_sha256) is not str
        or re.fullmatch(r"[0-9a-f]{64}", expected_sha256) is None
        or hashlib.sha256(capture_bytes).hexdigest() != expected_sha256
    ):
        raise ValueError("scan capture pin or size mismatch")
    if (
        type(controls) is not dict
        or type(controls.get("policy_evidence_version")) is not int
        or controls["policy_evidence_version"] != 1
        or arm not in ("fixed", "candidate")
    ):
        raise ValueError("scan policy evidence required")
    try:
        raw = native_blocks.read_json(capture_bytes, strict_numbers=True)
        mode = "fixed" if arm == "fixed" else "observe"
        resources, status, effective = native_blocks.inspect_capture(
            "scan", {}, trace, raw, controls, dict(mode=mode, prefetch=None)
        )
        if effective.get("admission") != mode:
            raise ValueError("scan effective policy mismatch")
        return dict(
            format="successor-scan-diagnostic-v1",
            effective_work=effective_work,
            input_binding="unavailable",
            resources=resources,
            status=status,
            policy=effective,
        )
    except (KeyError, TypeError, json.JSONDecodeError) as error:
        raise ValueError("malformed scan capture") from error


def inspect_witnessed(
    ledger_bytes,
    ledger_sha256,
    capture_bytes,
    expected_sha256,
    *,
    max_ledger_bytes,
    ledger,
    native_blocks,
    controls,
    arm,
    max_offers,
    max_window_ns,
    max_payload_bytes,
    max_capture_bytes
):
    """Audit pinned scan bytes and the producer's exact parsed input witness.

    This checks what the producer reports parsing, not custody, execution
    identity, timing phases or qualification. Both pins are independent inputs.
    """
    if (
        type(max_ledger_bytes) is not int
        or max_ledger_bytes <= 0
        or type(ledger_bytes) is not bytes
        or not 0 < len(ledger_bytes) <= max_ledger_bytes
        or type(ledger_sha256) is not str
        or re.fullmatch(r"[0-9a-f]{64}", ledger_sha256) is None
        or hashlib.sha256(ledger_bytes).hexdigest() != ledger_sha256
    ):
        raise ValueError("scan ledger pin or size mismatch")
    try:
        trace = native_blocks.read_json(ledger_bytes, strict_numbers=True)
        result = inspect(
            trace,
            capture_bytes,
            expected_sha256,
            ledger=ledger,
            native_blocks=native_blocks,
            controls=controls,
            arm=arm,
            max_offers=max_offers,
            max_window_ns=max_window_ns,
            max_payload_bytes=max_payload_bytes,
            max_capture_bytes=max_capture_bytes,
        )
        capture = native_blocks.read_json(capture_bytes, strict_numbers=True)
        expected = dict(
            format="scan-input-v1",
            window_ns=trace["window_ns"],
            seed=trace["seed"],
            elements=trace["elements"],
            buffer_elements=trace["buffer_elements"],
            count=len(trace["offers"]),
            offers=[
                dict(
                    id=row["id"],
                    offer_ns=row["offer_ns"],
                    start_index=row["start_index"],
                )
                for row in trace["offers"]
            ],
        )
        # JSON encoding preserves boolean/integer distinctions in nested fields.
        if json.dumps(
            capture.get("input_witness"), sort_keys=True, separators=(",", ":")
        ) != json.dumps(expected, sort_keys=True, separators=(",", ":")):
            raise ValueError("scan parsed input witness mismatch")
        result["input_binding"] = "producer-parsed-input-v1"
        return result
    except (KeyError, TypeError, json.JSONDecodeError) as error:
        raise ValueError("malformed scan witness") from error
