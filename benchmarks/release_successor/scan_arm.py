"""Bounded paired scan diagnostics; no custody or release authority."""

import copy
import hashlib
import json
import re

import native_geometry
import scan_diagnostic

ARMS = ("fixed", "candidate")
MAX_BYTES = 16 * 1024 * 1024


def _render(trace):
    try:
        return json.dumps(
            trace,
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=True,
            allow_nan=False,
        ).encode("ascii")
    except (TypeError, ValueError, OverflowError) as error:
        raise ValueError("scan ledger cannot be rendered") from error


def _project(plan, block, ledger):
    if (
        type(block) is not dict
        or set(block) != {"trace"}
        or type(block["trace"]) is not dict
        or plan["cell"][0] != "scan"
    ):
        raise ValueError("invalid scan block")
    trace = block["trace"]
    geometry = plan["geometry"]
    effective = scan_diagnostic.project(
        trace,
        ledger=ledger,
        max_offers=sum(geometry["offers_per_block"].values()),
        max_window_ns=geometry["measurement_ns"],
        max_payload_bytes=geometry["memory_bytes"],
    )
    if trace["window_ns"] != geometry["measurement_ns"] or geometry[
        "offers_per_block"
    ] != {"scan": len(trace["offers"])}:
        raise ValueError("scan geometry mismatch")
    _render(trace)
    return effective


def _preflight(plan, limits, ledger_pins, pins, captures, budget, controls, ledger):
    native_geometry.validate_plan(plan, limits, lambda p, b: _project(p, b, ledger))
    if (
        type(controls) is not dict
        or type(controls.get("cpu")) is not int
        or controls["cpu"] < 0
        or controls.get("cache") not in ("warm", "cold")
        or controls.get("working_set") not in ("fits-llc", "exceeds-llc")
        or type(controls.get("defer_trace_drain")) is not bool
        or type(controls.get("target_llc_bytes")) is not int
        or controls["target_llc_bytes"] <= 0
        or controls.get("policy_evidence_version") != 1
        or type(controls.get("policy_evidence_version")) is not int
        or plan["geometry"]["placement"] != [controls["cpu"]]
        or type(budget) is not int
        or budget <= 0
    ):
        raise ValueError("invalid scan controls or budget")
    slots = plan["slots"]
    if any(
        type(x) is not list or len(x) != len(slots)
        for x in (ledger_pins, pins, captures)
    ):
        raise ValueError("scan slot coverage mismatch")
    size, seen = 0, set()
    for slot, ledgers, pinned, captured in zip(
        slots, ledger_pins, pins, captures, strict=True
    ):
        for entry in (ledgers, pinned, captured):
            if type(entry) is not dict or any(
                type(entry.get(k)) is not type(slot[k]) or entry[k] != slot[k]
                for k in ("id", "coordinate", "order")
            ):
                raise ValueError("scan slot identity mismatch")
        if (
            set(ledgers) != {"id", "coordinate", "order", "blocks"}
            or type(ledgers["blocks"]) is not list
            or len(ledgers["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("scan ledger pin coverage mismatch")
        for block, pin in zip(slot["blocks"], ledgers["blocks"], strict=True):
            raw = _render(block["trace"])
            if (
                len(raw)
                > min(
                    MAX_BYTES,
                    plan["geometry"]["file_bytes"],
                    plan["geometry"]["record_bytes"],
                )
                or type(pin) is not str
                or hashlib.sha256(raw).hexdigest() != pin
            ):
                raise ValueError("scan ledger pin or byte bound mismatch")
            size += len(raw)
        for entry in (pinned, captured):
            if (
                set(entry) != {"id", "coordinate", "order", "arms"}
                or type(entry["arms"]) is not dict
                or set(entry["arms"]) != set(ARMS)
                or any(
                    type(entry["arms"][arm]) is not list
                    or len(entry["arms"][arm]) != len(slot["blocks"])
                    for arm in ARMS
                )
            ):
                raise ValueError("scan capture coverage mismatch")
        for arm in ARMS:
            for raw, pin in zip(
                captured["arms"][arm], pinned["arms"][arm], strict=True
            ):
                if (
                    type(raw) is not bytes
                    or not 0
                    < len(raw)
                    <= min(
                        MAX_BYTES,
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                    )
                    or type(pin) is not str
                    or re.fullmatch(r"[0-9a-f]{64}", pin) is None
                    or hashlib.sha256(raw).hexdigest() != pin
                    or pin in seen
                ):
                    raise ValueError("scan capture pin, reuse or byte bound mismatch")
                seen.add(pin)
                size += len(raw)
        if size > budget:
            raise ValueError("scan byte budget exceeded")
    return size, frozenset(seen)


def _replay(plan, ledger_pins, pins, captures, controls, ledger, native_blocks):
    output = []
    geometry = plan["geometry"]
    for slot, ledgers, pinned, captured in zip(
        plan["slots"], ledger_pins, pins, captures, strict=True
    ):
        arms = {}
        for arm in ARMS:
            blocks = []
            for block, ledger_pin, raw, pin in zip(
                slot["blocks"],
                ledgers["blocks"],
                captured["arms"][arm],
                pinned["arms"][arm],
                strict=True,
            ):
                report = scan_diagnostic.inspect_witnessed(
                    _render(block["trace"]),
                    ledger_pin,
                    raw,
                    pin,
                    max_ledger_bytes=min(
                        MAX_BYTES, geometry["file_bytes"], geometry["record_bytes"]
                    ),
                    ledger=ledger,
                    native_blocks=native_blocks,
                    controls=controls,
                    arm=arm,
                    max_offers=sum(geometry["offers_per_block"].values()),
                    max_window_ns=geometry["measurement_ns"],
                    max_payload_bytes=geometry["memory_bytes"],
                    max_capture_bytes=min(
                        MAX_BYTES, geometry["file_bytes"], geometry["record_bytes"]
                    ),
                )
                blocks.append(dict(sha256=pin, replay=report))
            arms[arm] = blocks
        output.append(
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                arms=arms,
            )
        )
    return dict(
        format="successor-scan-arm-diagnostic-v1",
        phase=plan["phase"],
        cell=plan["cell"],
        slots=output,
    )


def assemble(
    plan,
    limits,
    ledger_pins,
    pins,
    captures,
    budget,
    controls,
    *,
    ledger,
    native_blocks
):
    """Audit pinned scan blocks with independently trusted frozen modules."""
    plan, ledger_pins, pins, captures, controls = copy.deepcopy(
        (plan, ledger_pins, pins, captures, controls)
    )
    _preflight(plan, limits, ledger_pins, pins, captures, budget, controls, ledger)
    return _replay(plan, ledger_pins, pins, captures, controls, ledger, native_blocks)
