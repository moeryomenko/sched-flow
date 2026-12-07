"""Explicit synthetic scan projection and independent ledger pin binding."""

import hashlib

import native_matrix
import scan_arm


def family(plan, ledger):
    if (
        type(plan) is dict
        and type(plan.get("cell")) is list
        and plan["cell"]
        and plan["cell"][0] == "scan"
    ):
        if ledger is None or not callable(getattr(ledger, "validate_ledger", None)):
            raise ValueError("trusted scan ledger validator required")
        return "scan"
    return native_matrix._family(plan)


def project(plan, block, ledger):
    if family(plan, ledger) == "scan":
        return scan_arm._project(plan, block, ledger)
    return native_matrix._project(plan, block)


def validate_pins(plans, pins):
    """Check independent ordered pins against the exact canonical ledgers."""
    keys = [tuple(plan["cell"]) for plan in plans if plan["cell"][0] == "scan"]
    if type(pins) is not dict or set(pins) != set(keys):
        raise ValueError("scan ledger pin coverage mismatch")
    for plan in plans:
        key = tuple(plan["cell"])
        if key not in pins:
            continue
        slots = plan["slots"]
        entries = pins[key]
        if type(entries) is not list or len(entries) != len(slots):
            raise ValueError("scan ledger pin slot coverage mismatch")
        for slot, entry in zip(slots, entries, strict=True):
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
                raise ValueError("scan ledger pin slot mismatch")
            for block, pin in zip(slot["blocks"], entry["blocks"], strict=True):
                raw = scan_arm._render(block["trace"])
                if (
                    len(raw)
                    > min(
                        scan_arm.MAX_BYTES,
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                    )
                    or type(pin) is not str
                    or hashlib.sha256(raw).hexdigest() != pin
                ):
                    raise ValueError("scan ledger pin mismatch")
