"""Ordered paired CPU block diagnostics; no custody or release authority."""

import copy
import hashlib
import json
import re

import cpu_input
import cpu_projection
import native_geometry

ARMS = ("fixed", "candidate")
FAMILIES = {"chase": "chase", "mixed-ts-ves": "mixed"}
MAX_BYTES = 16 * 1024 * 1024
MAX_CYCLE_WORK = 16 * 1024 * 1024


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
        raise ValueError("CPU ledger cannot be rendered") from error


def _project(plan, block, adapter, controls):
    if (
        type(block) is not dict
        or set(block) != {"trace"}
        or type(block["trace"]) is not dict
        or plan["cell"][0] not in FAMILIES
    ):
        raise ValueError("invalid CPU block")
    trace, geometry = block["trace"], plan["geometry"]
    family, case, _ = plan["cell"]
    affine_case = f"affine-chase/{controls['cache']}/{controls['working_set']}"
    if trace.get("workload") == "affine-chase":
        if family != "chase" or case != affine_case:
            raise ValueError("affine CPU workload differs from cell")
    elif trace.get("workload") != FAMILIES[family] or (
        family == "chase" and case.startswith("affine-chase/")
    ):
        raise ValueError("CPU workload differs from cell")
    if type(trace.get("hops")) is not int or trace["hops"] < 2:
        raise ValueError("CPU prefetch contrast requires at least two hops")
    if (
        type(trace.get("table_elements")) is not int
        or type(trace.get("chains")) is not int
        or type(trace.get("offers")) is not list
        or (
            4 * trace["table_elements"]
            + 8 * trace["chains"] * len(trace["offers"])
            + (
                4 * trace["table_elements"] + 4 * 4096 * len(trace["offers"])
                if trace.get("workload") == "affine-chase"
                else 0
            )
        )
        > geometry["memory_bytes"]
    ):
        raise ValueError("CPU managed payload exceeds plan memory")
    result = cpu_projection.project(
        trace,
        adapter=adapter,
        line_bytes=controls["line_bytes"],
        max_offers=sum(geometry["offers_per_block"].values()),
        max_elements=controls["max_elements"],
        max_window_ns=geometry["measurement_ns"],
        max_projection_bytes=geometry["scratch_bytes"],
    )
    counts = {}
    for offer in trace["offers"]:
        counts[offer["kind"]] = counts.get(offer["kind"], 0) + 1
    if (
        trace["window_ns"] != geometry["measurement_ns"]
        or counts != geometry["offers_per_block"]
    ):
        raise ValueError("CPU geometry differs from ledger")
    return result


def _validate_contract(plan, controls, contrast, adapter):
    if (
        type(controls) is not dict
        or set(controls)
        != {
            "cpu",
            "producer_cpu",
            "cache",
            "working_set",
            "target_llc_bytes",
            "pause_ns",
            "line_bytes",
            "max_elements",
        }
        or any(
            type(controls[k]) is not int or controls[k] < 0
            for k in ("cpu", "producer_cpu", "pause_ns")
        )
        or controls["cpu"] == controls["producer_cpu"]
        or controls["cache"] not in ("warm", "cold")
        or controls["working_set"] not in ("fits-llc", "exceeds-llc")
        or type(controls["target_llc_bytes"]) is not int
        or controls["target_llc_bytes"] <= 0
        or type(controls["max_elements"]) is not int
        or not 2 <= controls["max_elements"] <= min(adapter["MAX_ELEMENTS"], 1 << 20)
        or type(controls["line_bytes"]) is not int
        or not 4 <= controls["line_bytes"] <= 1024
        or controls["line_bytes"] & (controls["line_bytes"] - 1)
        or type(contrast) is not dict
        or set(contrast) != set(ARMS)
        or contrast
        != {
            "fixed": {"mode": "fixed", "prefetch": "demand"},
            "candidate": {"mode": "fixed", "prefetch": "next"},
        }
    ):
        raise ValueError("invalid CPU controls, contrast or budget")
    if (
        type(plan) is not dict
        or type(plan.get("geometry")) is not dict
        or type(plan["geometry"].get("blocks")) is not int
        or type(plan.get("slots")) is not list
        or len(plan["slots"]) * plan["geometry"]["blocks"] * controls["max_elements"]
        > MAX_CYCLE_WORK
    ):
        raise ValueError("CPU cycle projection work exceeds budget")
    if plan["geometry"].get("placement") != [controls["cpu"], controls["producer_cpu"]]:
        raise ValueError("CPU placement differs from plan")


def _preflight(
    plan, limits, ledger_pins, pins, captures, budget, controls, contrast, adapter
):
    if type(budget) is not int or budget <= 0:
        raise ValueError("invalid CPU byte budget")
    _validate_contract(plan, controls, contrast, adapter)
    native_geometry.validate_plan(
        plan, limits, lambda p, b: _project(p, b, adapter, controls)
    )
    geometry, slots = plan["geometry"], plan["slots"]
    if geometry["placement"] != [controls["cpu"], controls["producer_cpu"]]:
        raise ValueError("CPU placement differs from plan")
    if any(
        type(x) is not list or len(x) != len(slots)
        for x in (ledger_pins, pins, captures)
    ):
        raise ValueError("CPU slot coverage mismatch")
    size, seen = 0, set()
    cap = min(MAX_BYTES, geometry["file_bytes"], geometry["record_bytes"])
    for slot, ledgers, pinned, captured in zip(
        slots, ledger_pins, pins, captures, strict=True
    ):
        for entry in (ledgers, pinned, captured):
            if type(entry) is not dict or any(
                type(entry.get(k)) is not type(slot[k]) or entry[k] != slot[k]
                for k in ("id", "coordinate", "order")
            ):
                raise ValueError("CPU slot identity mismatch")
        if (
            set(ledgers) != {"id", "coordinate", "order", "blocks"}
            or type(ledgers["blocks"]) is not list
            or len(ledgers["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("CPU ledger pin coverage mismatch")
        for block, pin in zip(slot["blocks"], ledgers["blocks"], strict=True):
            raw = _render(block["trace"])
            if (
                len(raw) > cap
                or type(pin) is not str
                or hashlib.sha256(raw).hexdigest() != pin
            ):
                raise ValueError("CPU ledger pin or byte bound mismatch")
            size += len(raw)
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
                raise ValueError("CPU capture coverage mismatch")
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
                    raise ValueError("CPU capture pin, reuse or byte bound mismatch")
                seen.add(pin)
                size += len(raw)
        if size > budget:
            raise ValueError("CPU byte budget exceeded")
    return size, frozenset(seen)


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
    adapter,
    native_blocks,
):
    """Audit paired pinned blocks with independently trusted modules and bounds."""
    plan, ledger_pins, pins, captures, controls, contrast = copy.deepcopy(
        (plan, ledger_pins, pins, captures, controls, contrast)
    )
    _preflight(
        plan, limits, ledger_pins, pins, captures, budget, controls, contrast, adapter
    )
    output = []
    geometry = plan["geometry"]
    cap = min(MAX_BYTES, geometry["file_bytes"], geometry["record_bytes"])
    for slot, ledgers, pinned, captured in zip(
        plan["slots"], ledger_pins, pins, captures, strict=True
    ):
        arms = {}
        for arm in ARMS:
            reports = []
            for block, ledger_pin, raw, pin in zip(
                slot["blocks"],
                ledgers["blocks"],
                captured["arms"][arm],
                pinned["arms"][arm],
                strict=True,
            ):
                # Frozen CPU reconciliation uses the independently bound topology.
                decoded = native_blocks.read_json(raw, strict_numbers=True)
                topology = decoded.get("topology") if type(decoded) is dict else None
                llc = topology.get("llc") if type(topology) is dict else None
                if (
                    type(llc) is not dict
                    or type(llc.get("line_bytes")) is not int
                    or llc["line_bytes"] != controls["line_bytes"]
                ):
                    raise ValueError("CPU cache line size contradicts control")
                report = cpu_input.inspect(
                    _render(block["trace"]),
                    ledger_pin,
                    raw,
                    pin,
                    adapter=adapter,
                    native_blocks=native_blocks,
                    controls=controls,
                    requested=contrast[arm],
                    max_offers=sum(geometry["offers_per_block"].values()),
                    max_elements=controls["max_elements"],
                    max_window_ns=geometry["measurement_ns"],
                    max_capture_bytes=cap,
                    max_ledger_bytes=cap,
                )
                reports.append(dict(sha256=pin, replay=report))
            arms[arm] = reports
        output.append(
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                arms=arms,
            )
        )
    return dict(
        format="successor-cpu-arm-diagnostic-v1",
        phase=plan["phase"],
        cell=plan["cell"],
        slots=output,
    )
