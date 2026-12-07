"""Bounded paired cancellation diagnostics without qualification authority."""

import copy
import hashlib
import json
import re

import cancel_arm
import native_geometry

ARMS = ("fixed", "candidate")
CONTRAST = {"fixed": "cancel", "candidate": "retirement-first"}
MAX_LEDGER_BYTES = 65536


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
        raise ValueError("cancellation ledger cannot be rendered") from error


def _wire(trace, pressure):
    if not cancel_arm._bounded_trace(trace):
        raise ValueError("invalid bounded cancellation ledger")
    wire = cancel_arm._fn(pressure, "native_input")(trace).encode("ascii")
    if not wire.startswith(b"cancel "):
        raise ValueError("cancellation wire mode mismatch")
    result = b"cancel-successor-v1 " + wire[len(b"cancel ") :]
    if len(result) > cancel_arm.MAX_WIRE_BYTES:
        raise ValueError("cancellation wire exceeds bound")
    return result


def _project(plan, block, pressure):
    if (
        type(block) is not dict
        or set(block) != {"trace"}
        or type(block["trace"]) is not dict
        or plan["cell"][0] != "cancel"
    ):
        raise ValueError("invalid cancellation block")
    trace = block["trace"]
    wire = _wire(trace, pressure)
    geometry = plan["geometry"]
    if (
        trace["cutoff_ns"] != geometry["measurement_ns"]
        or trace["cutoff_ns"] != trace["window_ns"]
        or geometry["memory_bytes"] < 64
        or any(
            offer["offer_ns"] >= trace["cutoff_ns"]
            or (offer["kind"] == "target" and offer["stop_ns"] >= trace["cutoff_ns"])
            for offer in trace["offers"]
        )
    ):
        raise ValueError("cancellation cutoff or capacity mismatch")
    counts = {}
    for offer in trace["offers"]:
        if offer["offer_ns"] >= trace["cutoff_ns"]:
            continue
        kind = offer["target_phase"] if offer["kind"] == "target" else "background"
        counts[kind] = counts.get(kind, 0) + 1
    if set(counts) != {"idle", "queued", "committed", "background"}:
        raise ValueError("cancellation plan lacks a required class")
    if counts != geometry["offers_per_block"]:
        raise ValueError("cancellation class geometry mismatch")
    # The canonical producer wire contains all scheduled controls and ordered
    # rows, but no seed or other labels that do not alter the executed work.
    return dict(format="cancel-effective-wire-v1", wire=wire.decode("ascii"))


def _preflight(
    plan, limits, ledger_pins, pins, captures, budget, controls, contrast, pressure
):
    if (
        type(controls) is not dict
        or set(controls) != {"cpu"}
        or type(controls["cpu"]) is not int
        or controls["cpu"] < 0
        or type(contrast) is not dict
        or contrast != CONTRAST
        or type(budget) is not int
        or not 0 < budget <= cancel_arm.MAX_TOTAL_BYTES
    ):
        raise ValueError("invalid cancellation controls or budget")
    if (
        type(plan) is not dict
        or type(plan.get("geometry")) is not dict
        or type(plan["geometry"].get("blocks")) is not int
        or not 0 < plan["geometry"]["blocks"] <= cancel_arm.MAX_BLOCKS
        or type(plan.get("slots")) is not list
        or len(plan["slots"]) * plan["geometry"]["blocks"] > cancel_arm.MAX_BLOCKS
    ):
        raise ValueError("cancellation plan exceeds block bound")
    native_geometry.validate_plan(plan, limits, lambda p, b: _project(p, b, pressure))
    geometry, slots = plan["geometry"], plan["slots"]
    if geometry["placement"] != [controls["cpu"]]:
        raise ValueError("cancellation placement differs from plan")
    if any(
        type(x) is not list or len(x) != len(slots)
        for x in (ledger_pins, pins, captures)
    ):
        raise ValueError("cancellation slot coverage mismatch")
    cap = min(
        cancel_arm.MAX_CAPTURE_BYTES, geometry["file_bytes"], geometry["record_bytes"]
    )
    ledger_cap = min(MAX_LEDGER_BYTES, geometry["file_bytes"], geometry["record_bytes"])
    used, seen = 0, set()
    for slot, ledgers, pinned, captured in zip(
        slots, ledger_pins, pins, captures, strict=True
    ):
        for entry in (ledgers, pinned, captured):
            if type(entry) is not dict or any(
                type(entry.get(k)) is not type(slot[k]) or entry[k] != slot[k]
                for k in ("id", "coordinate", "order")
            ):
                raise ValueError("cancellation slot identity mismatch")
        if (
            set(ledgers) != {"id", "coordinate", "order", "blocks"}
            or type(ledgers["blocks"]) is not list
            or len(ledgers["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("cancellation ledger pin coverage mismatch")
        for block, pin in zip(slot["blocks"], ledgers["blocks"], strict=True):
            raw, wire = _render(block["trace"]), _wire(block["trace"], pressure)
            if (
                not 0 < len(raw) <= ledger_cap
                or type(pin) is not str
                or hashlib.sha256(raw).hexdigest() != pin
            ):
                raise ValueError("cancellation ledger pin or byte bound mismatch")
            used += len(raw) + len(wire) * 2
        for entry in (pinned, captured):
            if (
                set(entry) != {"id", "coordinate", "order", "arms"}
                or type(entry["arms"]) is not dict
                or set(entry["arms"]) != set(ARMS)
                or any(
                    type(entry["arms"][a]) is not list
                    or len(entry["arms"][a]) != len(slot["blocks"])
                    for a in ARMS
                )
            ):
                raise ValueError("cancellation capture coverage mismatch")
        for arm in ARMS:
            for raw, pin in zip(
                captured["arms"][arm], pinned["arms"][arm], strict=True
            ):
                if (
                    type(raw) is not bytes
                    or not 0 < len(raw) <= cap
                    or type(pin) is not str
                    or re.fullmatch(r"[0-9a-f]{64}", pin) is None
                    or hashlib.sha256(raw).hexdigest() != pin
                    or pin in seen
                ):
                    raise ValueError(
                        "cancellation capture pin, reuse or byte bound mismatch"
                    )
                seen.add(pin)
                used += len(raw)
        if used > budget:
            raise ValueError("cancellation byte budget exceeded")
    return used, frozenset(seen)


def assemble(
    plan,
    limits,
    ledger_pins,
    pins,
    captures,
    budget,
    controls,
    contrast,
    *,
    pressure,
    native_policy
):
    """Audit paired pinned blocks with independently trusted modules and bounds."""
    plan, ledger_pins, pins, captures, controls, contrast = copy.deepcopy(
        (plan, ledger_pins, pins, captures, controls, contrast)
    )
    _preflight(
        plan, limits, ledger_pins, pins, captures, budget, controls, contrast, pressure
    )
    output = []
    for slot, pinned, captured in zip(plan["slots"], pins, captures, strict=True):
        arms = {}
        for arm in ARMS:
            promises, blocks = [], []
            for index, (block, raw, capture_pin) in enumerate(
                zip(
                    slot["blocks"],
                    captured["arms"][arm],
                    pinned["arms"][arm],
                    strict=True,
                )
            ):
                wire = _wire(block["trace"], pressure)
                promises.append(
                    dict(
                        ordinal=index,
                        wire_sha256=hashlib.sha256(wire).hexdigest(),
                        capture_sha256=capture_pin,
                    )
                )
                blocks.append(
                    dict(ordinal=index, trace=block["trace"], wire=wire, capture=raw)
                )
            arms[arm] = cancel_arm.aggregate(
                promises,
                blocks,
                cutoff_ns=plan["geometry"]["measurement_ns"],
                cpu=controls["cpu"],
                policy=contrast[arm],
                budget=budget,
                pressure=pressure,
                native_policy=native_policy,
                allow_repeated_wires=True,
                include_trace_loss=True,
            )
        available = all(
            arms[a]["peak_retained_bytes"] is not None
            and all(
                b["policy_exercised"] and b["trace_loss_count"] == 0
                for b in arms[a]["blocks"]
            )
            for a in ARMS
        )
        output.append(
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                arms=arms,
                comparison="not-scored" if available else "inconclusive",
            )
        )
    return dict(
        format="successor-cancel-paired-diagnostic-v1",
        phase=plan["phase"],
        cell=plan["cell"],
        slots=output,
    )
