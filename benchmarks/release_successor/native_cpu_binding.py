"""Synthetic signed CPU plan projection, pin binding and diagnostic replay.

The caller authenticates all inputs; this module establishes no operational
custody, lab authority, phase chronology or qualification.
"""

import copy
import hashlib

import cpu_arm
import native_geometry
import native_scan_binding
import request


def family(plan, scan_ledger, cpu_adapter):
    if (
        type(plan) is dict
        and type(plan.get("cell")) is list
        and plan["cell"]
        and plan["cell"][0] in cpu_arm.FAMILIES
    ):
        if (
            type(cpu_adapter) is not dict
            or not callable(cpu_adapter.get("validate_ledger"))
            or not callable(cpu_adapter.get("cycle_table"))
            or type(cpu_adapter.get("MAX_ELEMENTS")) is not int
        ):
            raise ValueError("trusted CPU adapter required")
        return "cpu"
    return native_scan_binding.family(plan, scan_ledger)


def controls(plan, adapter):
    """Require signed CPU controls and contrast to be identical in every block."""
    try:
        slots = plan["slots"]
        if type(slots) is not list or not slots:
            raise ValueError("CPU control coverage mismatch")
        reference = None
        for slot in slots:
            if (
                type(slot) is not dict
                or type(slot.get("blocks")) is not list
                or not slot["blocks"]
            ):
                raise ValueError("CPU control coverage mismatch")
            for block in slot["blocks"]:
                if type(block) is not dict or set(block) != {
                    "trace",
                    "controls",
                    "contrast",
                }:
                    raise ValueError("CPU signed block fields mismatch")
                current = (block["controls"], block["contrast"])
                if reference is None:
                    reference = current
                    cpu_arm._validate_contract(plan, *reference, adapter)
                else:
                    cpu_arm._validate_contract(plan, *current, adapter)
                    if request.canonical(current) != request.canonical(reference):
                        raise ValueError("CPU controls differ across blocks")
        return reference
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed CPU controls") from error


def validate_work(plans, scan_ledger, cpu_adapter):
    """Bound aggregate CPU cycle work before generating any graph."""
    total = 0
    for plan in plans:
        if family(plan, scan_ledger, cpu_adapter) != "cpu":
            continue
        committed, _ = controls(plan, cpu_adapter)
        blocks = plan["geometry"]["blocks"]
        if type(blocks) is not int or blocks <= 0:
            raise ValueError("invalid CPU block count")
        total += len(plan["slots"]) * blocks * committed["max_elements"]
        if total > cpu_arm.MAX_CYCLE_WORK:
            raise ValueError("aggregate CPU cycle work exceeds budget")
    return total


def project(plan, block, scan_ledger, cpu_adapter):
    if family(plan, scan_ledger, cpu_adapter) != "cpu":
        return native_scan_binding.project(plan, block, scan_ledger)
    if type(block) is not dict or set(block) != {"trace", "controls", "contrast"}:
        raise ValueError("CPU signed block fields mismatch")
    cpu_arm._validate_contract(plan, block["controls"], block["contrast"], cpu_adapter)
    result = cpu_arm._project(
        plan, {"trace": block["trace"]}, cpu_adapter, block["controls"]
    )
    # Controls are signed via the slot, but control relabeling does not create
    # independent graph work for cross-slot or cross-cell deduplication.
    del result["line_bytes"]
    return result


def validate_pins(plans, pins):
    """Bind every canonical CPU ledger to an independent ordered pin."""
    keys = [
        tuple(plan["cell"]) for plan in plans if plan["cell"][0] in cpu_arm.FAMILIES
    ]
    if type(pins) is not dict or set(pins) != set(keys):
        raise ValueError("CPU ledger pin coverage mismatch")
    for plan in plans:
        key = tuple(plan["cell"])
        if key not in pins:
            continue
        entries = pins[key]
        if type(entries) is not list or len(entries) != len(plan["slots"]):
            raise ValueError("CPU ledger pin slot coverage mismatch")
        for slot, entry in zip(plan["slots"], entries, strict=True):
            if (
                type(entry) is not dict
                or set(entry) != {"id", "coordinate", "order", "blocks"}
                or any(
                    type(entry.get(k)) is not type(slot[k]) or entry[k] != slot[k]
                    for k in ("id", "coordinate", "order")
                )
                or type(entry["blocks"]) is not list
                or len(entry["blocks"]) != len(slot["blocks"])
            ):
                raise ValueError("CPU ledger pin slot mismatch")
            for block, pin in zip(slot["blocks"], entry["blocks"], strict=True):
                raw = cpu_arm._render(block["trace"])
                if (
                    len(raw)
                    > min(
                        cpu_arm.MAX_BYTES,
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                    )
                    or type(pin) is not str
                    or hashlib.sha256(raw).hexdigest() != pin
                ):
                    raise ValueError("CPU ledger pin mismatch")


def assemble(
    plan,
    limits,
    ledger_pins,
    pins,
    captures,
    budget,
    *,
    adapter,
    native_blocks,
    expected_controls,
    expected_contrast
):
    """Replay a signed CPU plan only with the same independently supplied controls."""
    signed_controls, signed_contrast = controls(plan, adapter)
    if request.canonical(signed_controls) != request.canonical(
        expected_controls
    ) or request.canonical(signed_contrast) != request.canonical(expected_contrast):
        raise ValueError("independent CPU controls contradict signed plan")
    native_geometry.validate_plan(
        plan, limits, lambda p, b: project(p, b, None, adapter)
    )
    validate_pins([plan], {tuple(plan["cell"]): ledger_pins})
    simplified = copy.deepcopy(plan)
    for slot in simplified["slots"]:
        slot["blocks"] = [{"trace": block["trace"]} for block in slot["blocks"]]
    return cpu_arm.assemble(
        simplified,
        limits,
        ledger_pins,
        pins,
        captures,
        budget,
        signed_controls,
        signed_contrast,
        adapter=adapter,
        native_blocks=native_blocks,
    )
