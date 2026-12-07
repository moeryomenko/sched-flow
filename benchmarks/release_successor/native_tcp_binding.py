"""Synthetic signed TCP plan binding and diagnostic replay.

No network isolation, operational custody, lab or release authority is implied.
"""

import copy
import hashlib

import native_cpu_binding
import native_geometry
import request
import tcp_arm
import tcp_input_witness

MAX_FRAME_WORK = 262144


def family(plan, scan_ledger, cpu_adapter, tcp_adapter):
    if (
        type(plan) is dict
        and type(plan.get("cell")) is list
        and plan["cell"]
        and plan["cell"][0] == "ordinary-tcp"
    ):
        if type(tcp_adapter) is not dict or not callable(
            tcp_adapter.get("validate_ledger")
        ):
            raise ValueError("trusted TCP adapter required")
        return "tcp"
    return native_cpu_binding.family(plan, scan_ledger, cpu_adapter)


def controls(plan):
    """Require signed CPU and fixed contrast to agree for all TCP blocks."""
    try:
        slots = plan["slots"]
        if type(slots) is not list or not slots:
            raise ValueError("TCP control coverage mismatch")
        reference = None
        for slot in slots:
            if (
                type(slot) is not dict
                or type(slot.get("blocks")) is not list
                or not slot["blocks"]
            ):
                raise ValueError("TCP control coverage mismatch")
            for block in slot["blocks"]:
                if type(block) is not dict or set(block) != {
                    "trace",
                    "controls",
                    "contrast",
                }:
                    raise ValueError("TCP signed block fields mismatch")
                current = (block["controls"], block["contrast"])
                value, contrast = current
                if (
                    type(value) is not dict
                    or set(value) != {"cpu"}
                    or type(value["cpu"]) is not int
                    or value["cpu"] < 0
                    or type(contrast) is not dict
                    or contrast != tcp_arm.CONTRAST
                    or plan["geometry"]["placement"] != [value["cpu"]]
                ):
                    raise ValueError("invalid signed TCP controls or contrast")
                if reference is None:
                    reference = current
                elif request.canonical(current) != request.canonical(reference):
                    raise ValueError("TCP controls differ across blocks")
        return reference
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed TCP controls") from error


def validate_work(plans, scan_ledger, cpu_adapter, tcp_adapter):
    """Bound aggregate TCP frame projection before generating any frame."""
    native_cpu_binding.validate_work(
        [p for p in plans if family(p, scan_ledger, cpu_adapter, tcp_adapter) != "tcp"],
        scan_ledger,
        cpu_adapter,
    )
    frames = 0
    for plan in plans:
        if family(plan, scan_ledger, cpu_adapter, tcp_adapter) != "tcp":
            continue
        controls(plan)
        geometry = plan["geometry"]
        blocks, offers = geometry.get("blocks"), geometry.get("offers_per_block")
        if (
            type(blocks) is not int
            or blocks <= 0
            or type(offers) is not dict
            or set(offers) != {"tcp"}
            or type(offers["tcp"]) is not int
            or not 1 <= offers["tcp"] <= 64
        ):
            raise ValueError("invalid TCP projection geometry")
        frames += len(plan["slots"]) * blocks * offers["tcp"]
        if frames > MAX_FRAME_WORK:
            raise ValueError("aggregate TCP frame work exceeds budget")
    return frames


def project(plan, block, scan_ledger, cpu_adapter, tcp_adapter):
    if family(plan, scan_ledger, cpu_adapter, tcp_adapter) != "tcp":
        return native_cpu_binding.project(plan, block, scan_ledger, cpu_adapter)
    if type(block) is not dict or set(block) != {"trace", "controls", "contrast"}:
        raise ValueError("TCP signed block fields mismatch")
    value, contrast = block["controls"], block["contrast"]
    if (
        type(value) is not dict
        or set(value) != {"cpu"}
        or type(value["cpu"]) is not int
        or value["cpu"] < 0
        or type(contrast) is not dict
        or contrast != tcp_arm.CONTRAST
        or plan["geometry"]["placement"] != [value["cpu"]]
    ):
        raise ValueError("invalid signed TCP controls or contrast")
    return tcp_arm._project(plan, {"trace": block["trace"]}, tcp_adapter)


def validate_pins(plans, pins):
    keys = [tuple(plan["cell"]) for plan in plans if plan["cell"][0] == "ordinary-tcp"]
    if type(pins) is not dict or set(pins) != set(keys):
        raise ValueError("TCP ledger pin coverage mismatch")
    for plan in plans:
        key = tuple(plan["cell"])
        if key not in pins:
            continue
        entries = pins[key]
        if type(entries) is not list or len(entries) != len(plan["slots"]):
            raise ValueError("TCP ledger pin slot coverage mismatch")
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
                raise ValueError("TCP ledger pin slot mismatch")
            for block, pin in zip(slot["blocks"], entry["blocks"], strict=True):
                raw = tcp_arm._render(block["trace"])
                if (
                    len(raw)
                    > min(
                        tcp_input_witness.MAX_LEDGER_BYTES,
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                    )
                    or type(pin) is not str
                    or hashlib.sha256(raw).hexdigest() != pin
                ):
                    raise ValueError("TCP ledger pin mismatch")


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
    """Replay signed TCP plan with independently supplied matching controls."""
    committed, contrast = controls(plan)
    if request.canonical(committed) != request.canonical(
        expected_controls
    ) or request.canonical(contrast) != request.canonical(expected_contrast):
        raise ValueError("independent TCP controls contradict signed plan")
    validate_work([plan], None, None, adapter)
    native_geometry.validate_plan(
        plan, limits, lambda p, b: project(p, b, None, None, adapter)
    )
    validate_pins([plan], {tuple(plan["cell"]): ledger_pins})
    simplified = copy.deepcopy(plan)
    for slot in simplified["slots"]:
        slot["blocks"] = [{"trace": block["trace"]} for block in slot["blocks"]]
    return tcp_arm.assemble(
        simplified,
        limits,
        ledger_pins,
        pins,
        captures,
        budget,
        committed,
        contrast,
        adapter=adapter,
        native_blocks=native_blocks,
    )
