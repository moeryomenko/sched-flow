"""Bounded, ordered diagnostic assembly of successor pressure captures.

The caller authenticates the plan, pins, controls, frozen modules and limits.
This module establishes neither custody nor qualification.
"""

import copy
import hashlib
import json
import re

import memory_input
import memory_retention as memory_retention_audit
import native_geometry
import pressure_replay
import shutdown_input

ARMS = ("fixed", "candidate")
MAX_BYTES = 16 * 1024 * 1024


def _controls(trace, family, load):
    if trace.get("load") != load:
        raise ValueError("trace load differs from cell")
    if family == "memory":
        return {key: trace[key] for key in ("load", "cutoff_ns", "no_observers")}
    return {
        key: trace[key]
        for key in ("load", "cutoff_ns", "seal_coordinate", "timeout_control")
    }


def _project(plan, block):
    if (
        type(block) is not dict
        or set(block) != {"trace"}
        or type(block["trace"]) is not dict
    ):
        raise ValueError("invalid pressure block")
    family, _, load = plan["cell"]
    if family not in ("memory", "shutdown"):
        raise ValueError("unsupported pressure family")
    trace = block["trace"]
    adapter = memory_input if family == "memory" else shutdown_input
    adapter.validate(trace, **_controls(trace, family, load))
    if trace["cutoff_ns"] != plan["geometry"]["measurement_ns"]:
        raise ValueError("pressure cutoff differs from geometry")
    if any(offer["offer_ns"] >= trace["cutoff_ns"] for offer in trace["offers"]):
        raise ValueError("cropped pressure schedules are unsupported")
    counts = {}
    for offer in trace["offers"]:
        counts[offer["kind"]] = counts.get(offer["kind"], 0) + 1
    if counts != plan["geometry"]["offers_per_block"]:
        raise ValueError("pressure offer geometry mismatch")
    return adapter.effective(trace)


def assemble(
    plan,
    limits,
    pins,
    captures,
    budget,
    policy_controls,
    *,
    pressure,
    native_blocks,
    native_policy,
    retention=False,
    ledger_pins=None,
):
    """Audit ordered capture bytes, retaining actual per-arm populations.

    Slot entries have id, coordinate, order and arms; each arm is an ordered
    list of digests (pins) or bytes (captures). All byte checks precede JSON
    parsing. Callers must independently authenticate every input and module.
    """
    if type(retention) is not bool or (not retention and ledger_pins is not None):
        raise ValueError("invalid memory retention option")
    plan, pins, captures, policy_controls, ledger_pins = copy.deepcopy(
        (plan, pins, captures, policy_controls, ledger_pins)
    )
    _preflight(plan, limits, pins, captures, budget, policy_controls)
    if retention:
        _retention_pins(plan, ledger_pins, pins)
    return _replay(
        plan,
        pins,
        captures,
        policy_controls,
        pressure=pressure,
        native_blocks=native_blocks,
        native_policy=native_policy,
        retention=retention,
    )


def _retention_pins(plan, ledger_pins, pins):
    """Check every independently supplied ordered memory wire pin."""
    if (
        plan["cell"][0] != "memory"
        or type(ledger_pins) is not list
        or len(ledger_pins) != len(plan["slots"])
    ):
        raise ValueError("memory retention ledger pin coverage mismatch")
    seen = set()
    for captured in pins:
        for arm in ARMS:
            for digest in captured["arms"][arm]:
                if digest in seen:
                    raise ValueError("memory retention capture reused")
                seen.add(digest)
    for slot, entry in zip(plan["slots"], ledger_pins, strict=True):
        if (
            type(entry) is not dict
            or set(entry) != {"id", "coordinate", "order", "blocks"}
            or any(
                type(entry[k]) is not type(slot[k]) or entry[k] != slot[k]
                for k in ("id", "coordinate", "order")
            )
            or type(entry["blocks"]) is not list
            or len(entry["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("memory retention ledger pin identity mismatch")
        for block, pin in zip(slot["blocks"], entry["blocks"], strict=True):
            wire = memory_input.wire(block["trace"]).encode("ascii")
            if (
                not 0 < len(wire) <= memory_retention_audit.MAX_WIRE_BYTES
                or type(pin) is not str
                or hashlib.sha256(wire).hexdigest() != pin
            ):
                raise ValueError("memory retention ledger pin mismatch")


def _preflight(plan, limits, pins, captures, budget, policy_controls):
    native_geometry.validate_plan(plan, limits, _project)
    if (
        type(policy_controls) is not dict
        or type(policy_controls.get("cpu")) is not int
        or plan["geometry"]["placement"] != [policy_controls["cpu"]]
    ):
        raise ValueError("pressure placement mismatch")
    if type(budget) is not int or budget <= 0:
        raise ValueError("invalid combined byte budget")
    if (
        type(pins) is not list
        or type(captures) is not list
        or len(pins) != len(plan["slots"])
        or len(captures) != len(plan["slots"])
    ):
        raise ValueError("slot coverage mismatch")
    size, seen = 0, {}
    for slot, pinned, captured in zip(plan["slots"], pins, captures):
        for entry in (pinned, captured):
            if (
                type(entry) is not dict
                or set(entry) != {"id", "coordinate", "order", "arms"}
                or any(
                    type(entry[k]) is not type(slot[k]) or entry[k] != slot[k]
                    for k in ("id", "coordinate", "order")
                )
                or type(entry["arms"]) is not dict
                or set(entry["arms"]) != set(ARMS)
                or any(
                    type(entry["arms"][a]) is not list
                    or len(entry["arms"][a]) != len(slot["blocks"])
                    for a in ARMS
                )
            ):
                raise ValueError("slot identity or block coverage mismatch")
        for arm in ARMS:
            for raw, digest in zip(captured["arms"][arm], pinned["arms"][arm]):
                if (
                    type(raw) is not bytes
                    or not 0
                    < len(raw)
                    <= min(
                        MAX_BYTES,
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                    )
                    or type(digest) is not str
                    or re.fullmatch(r"[0-9a-f]{64}", digest) is None
                    or hashlib.sha256(raw).hexdigest() != digest
                ):
                    raise ValueError("capture pin or byte bound mismatch")
                owner = (slot["id"], arm)
                if digest in seen and seen[digest] != owner:
                    raise ValueError("capture reused across slots or arms")
                seen[digest] = owner
                size += len(raw)
                if size > budget:
                    raise ValueError("combined capture budget exceeded")
    return size, frozenset(seen)


def _replay(
    plan,
    pins,
    captures,
    policy_controls,
    *,
    pressure,
    native_blocks,
    native_policy,
    retention=False,
):
    output = []
    for slot, pinned, captured in zip(plan["slots"], pins, captures):
        arms = {}
        retention_arms = {}
        for arm in ARMS:
            blocks = []
            peaks = []
            for index, descriptor in enumerate(slot["blocks"]):
                trace = descriptor["trace"]
                raw, digest = captured["arms"][arm][index], pinned["arms"][arm][index]
                summary = pressure_replay.bind(
                    trace,
                    _controls(trace, plan["cell"][0], plan["cell"][2]),
                    raw,
                    digest,
                    pressure=pressure,
                    native_blocks=native_blocks,
                    native_policy=native_policy,
                    contrast=dict(version=1, arm=arm, controls=policy_controls),
                    include_populations=True,
                )
                if retention:
                    decoded = json.loads(
                        raw,
                        object_pairs_hook=pressure_replay._object,
                        parse_constant=pressure_replay._nonfinite,
                    )
                    peak = memory_retention_audit._inspect_audited(
                        trace, decoded, plan["geometry"]["measurement_ns"], arm, summary
                    )["peak_retained_bytes"]
                    peaks.append(peak)
                blocks.append(dict(sha256=digest, replay=summary))
            arms[arm] = blocks
            if retention:
                retention_arms[arm] = dict(
                    exact_blocks=sum(peak is not None for peak in peaks),
                    blocks=len(peaks),
                    peak_retained_bytes=(
                        max(peaks) if all(peak is not None for peak in peaks) else None
                    ),
                )
        output.append(
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                arms=arms,
                **(
                    {
                        "retention": {
                            "format": "memory-arm-retention-diagnostic-v1",
                            "cutoff_ns": plan["geometry"]["measurement_ns"],
                            "arms": retention_arms,
                        }
                    }
                    if retention
                    else {}
                ),
            )
        )
    return dict(
        format="successor-pressure-arm-diagnostic-v1",
        phase=plan["phase"],
        cell=plan["cell"],
        slots=output,
    )
