"""Synthetic signed FILE and cancellation metadata and diagnostic binding."""

import copy
import hashlib

import cancel_arm
import cancel_pairs
import file_arm
import file_input_witness
import native_geometry
import native_tcp_binding
import request


def family(plan, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure):
    if type(plan) is dict and type(plan.get("cell")) is list and plan["cell"]:
        name = plan["cell"][0]
        if name == "file":
            if type(file_adapter) is not dict or not callable(
                file_adapter.get("validate_ledger")
            ):
                raise ValueError("trusted FILE adapter required")
            return "file"
        if name == "cancel":
            native_input = (
                cancel_pressure.get("native_input")
                if type(cancel_pressure) is dict
                else getattr(cancel_pressure, "native_input", None)
            )
            if not callable(native_input):
                raise ValueError("trusted cancellation adapter required")
            return "cancel"
    return native_tcp_binding.family(plan, scan_ledger, cpu_adapter, tcp_adapter)


def _block_controls(plan, block, kind):
    if kind not in ("file", "cancel"):
        raise ValueError("unsupported signed I/O family")
    if type(block) is not dict or set(block) != {"trace", "controls", "contrast"}:
        raise ValueError("I/O signed block fields mismatch")
    value, contrast = block["controls"], block["contrast"]
    expected = file_arm.CONTRAST if kind == "file" else cancel_pairs.CONTRAST
    if (
        type(value) is not dict
        or set(value) != {"cpu"}
        or type(value["cpu"]) is not int
        or value["cpu"] < 0
        or type(contrast) is not dict
        or contrast != expected
        or plan["geometry"]["placement"] != [value["cpu"]]
    ):
        raise ValueError("invalid signed I/O controls or contrast")
    return value, contrast


def controls(plan, kind):
    """Require exact controls and contrast across every signed block."""
    if kind not in ("file", "cancel"):
        raise ValueError("unsupported signed I/O family")
    try:
        slots = plan["slots"]
        if type(slots) is not list or not slots:
            raise ValueError("I/O control coverage mismatch")
        reference = None
        for slot in slots:
            if (
                type(slot) is not dict
                or type(slot.get("blocks")) is not list
                or not slot["blocks"]
            ):
                raise ValueError("I/O control coverage mismatch")
            for block in slot["blocks"]:
                current = _block_controls(plan, block, kind)
                if reference is None:
                    reference = current
                elif request.canonical(current) != request.canonical(reference):
                    raise ValueError("I/O controls differ across blocks")
        return reference
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed I/O controls") from error


def validate_work(
    plans, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure
):
    remaining = []
    total_cancel = 0
    for plan in plans:
        kind = family(
            plan, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure
        )
        if kind not in ("file", "cancel"):
            remaining.append(plan)
            continue
        if kind == "cancel":
            geometry = plan.get("geometry")
            slots = plan.get("slots")
            blocks = geometry.get("blocks") if type(geometry) is dict else None
            if (
                type(blocks) is not int
                or blocks <= 0
                or type(slots) is not list
                or any(
                    type(slot) is not dict
                    or type(slot.get("blocks")) is not list
                    or len(slot["blocks"]) != blocks
                    for slot in slots
                )
            ):
                raise ValueError("invalid cancellation block geometry")
            total_cancel += len(slots) * blocks
            if total_cancel > cancel_arm.MAX_BLOCKS:
                raise ValueError("aggregate cancellation blocks exceed bound")
        controls(plan, kind)
    native_tcp_binding.validate_work(remaining, scan_ledger, cpu_adapter, tcp_adapter)


def project(
    plan, block, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure
):
    kind = family(
        plan, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure
    )
    if kind not in ("file", "cancel"):
        return native_tcp_binding.project(
            plan, block, scan_ledger, cpu_adapter, tcp_adapter
        )
    _block_controls(plan, block, kind)
    if kind == "file":
        return file_arm._project(plan, {"trace": block["trace"]}, file_adapter)
    return cancel_pairs._project(plan, {"trace": block["trace"]}, cancel_pressure)


def validate_pins_and_controls(plans, pins, bindings):
    """Check independent ordered ledger pins and controls before payload reads."""
    keys = [tuple(p["cell"]) for p in plans if p["cell"][0] in ("file", "cancel")]
    if (
        type(pins) is not dict
        or set(pins) != set(keys)
        or type(bindings) is not dict
        or set(bindings) != set(keys)
    ):
        raise ValueError("I/O independent binding coverage mismatch")
    for plan in plans:
        key = tuple(plan["cell"])
        if key not in pins:
            continue
        kind = key[0]
        committed, contrast = controls(plan, kind)
        expected = bindings[key]
        if (
            type(expected) is not dict
            or set(expected) != {"controls", "contrast"}
            or request.canonical((committed, contrast))
            != request.canonical((expected["controls"], expected["contrast"]))
        ):
            raise ValueError("independent I/O controls contradict signed plan")
        entries = pins[key]
        if type(entries) is not list or len(entries) != len(plan["slots"]):
            raise ValueError("I/O ledger pin slot coverage mismatch")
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
                raise ValueError("I/O ledger pin slot mismatch")
            for block, pin in zip(slot["blocks"], entry["blocks"], strict=True):
                raw = (file_arm._render if kind == "file" else cancel_pairs._render)(
                    block["trace"]
                )
                max_bytes = (
                    file_input_witness.MAX_LEDGER_BYTES
                    if kind == "file"
                    else cancel_pairs.MAX_LEDGER_BYTES
                )
                if (
                    not 0
                    < len(raw)
                    <= min(
                        max_bytes,
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                    )
                    or type(pin) is not str
                    or hashlib.sha256(raw).hexdigest() != pin
                ):
                    raise ValueError("I/O ledger pin mismatch")


def assemble(
    plan,
    limits,
    ledger_pins,
    pins,
    captures,
    budget,
    *,
    file_adapter=None,
    cancel_pressure=None,
    native_blocks=None,
    native_policy=None,
    expected_controls,
    expected_contrast,
    file_retention=False,
):
    """Audit snapshots only after independently matching signed controls."""
    if type(file_retention) is not bool:
        raise ValueError("invalid FILE retention option")
    kind = family(plan, None, None, None, file_adapter, cancel_pressure)
    if kind not in ("file", "cancel"):
        raise ValueError("FILE or cancellation plan required")
    if file_retention and kind != "file":
        raise ValueError("FILE retention option requires FILE plan")
    key = tuple(plan["cell"])
    validate_pins_and_controls(
        [plan],
        {key: ledger_pins},
        {key: dict(controls=expected_controls, contrast=expected_contrast)},
    )
    validate_work([plan], None, None, None, file_adapter, cancel_pressure)
    native_geometry.validate_plan(
        plan,
        limits,
        lambda p, b: project(p, b, None, None, None, file_adapter, cancel_pressure),
    )
    committed, contrast = controls(plan, kind)
    simplified = copy.deepcopy(plan)
    for slot in simplified["slots"]:
        slot["blocks"] = [{"trace": block["trace"]} for block in slot["blocks"]]
    if kind == "file":
        return file_arm.assemble(
            simplified,
            limits,
            ledger_pins,
            pins,
            captures,
            budget,
            committed,
            contrast,
            adapter=file_adapter,
            native_blocks=native_blocks,
            retention=file_retention,
        )
    return cancel_pairs.assemble(
        simplified,
        limits,
        ledger_pins,
        pins,
        captures,
        budget,
        committed,
        contrast,
        pressure=cancel_pressure,
        native_policy=native_policy,
    )
