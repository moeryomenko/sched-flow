"""Ordered paired ordinary-TCP diagnostics without custody or release authority.

Each cell supplies a plan, independently pinned canonical JSON ledgers and
capture snapshots, exact CPU and the one-shot/multishot contrast. Plans use
native_geometry slot and block shapes; each block contains a frozen TCP trace.
The producer witness records parsed input, while the frozen adapter audits the
reported backend and fallback. An observed fallback makes the comparison
unavailable. The diagnostic does not establish process identity, independent
network isolation, custody, execution phases, or release qualification. The
known buffer and minimum chunk-slot bound is necessary but does not establish
a full process memory envelope or the actual chunk-record allocation size.
"""

import copy
import hashlib
import json
import re

import native_geometry
import tcp_input_witness

ARMS = ("fixed", "candidate")
CONTRAST = {"fixed": "one-shot", "candidate": "multishot"}
FRAME_BYTES = 257
PROVIDER_BYTES = 8 * 4096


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
        raise ValueError("TCP ledger cannot be rendered") from error


def _project(plan, block, adapter):
    if (
        type(block) is not dict
        or set(block) != {"trace"}
        or type(block["trace"]) is not dict
        or plan["cell"][0] != "ordinary-tcp"
    ):
        raise ValueError("invalid TCP block")
    trace = block["trace"]
    adapter["validate_ledger"](trace)
    geometry = plan["geometry"]
    if (
        trace["kind"] != "tcp"
        or trace["window_ns"] != geometry["measurement_ns"]
        or geometry["offers_per_block"] != {"tcp": len(trace["offers"])}
    ):
        raise ValueError("TCP geometry differs from ledger")
    # Each nonempty wire byte can reserve one chunk record; its exact ABI
    # size is not witnessed, so one byte per record is only a necessary floor.
    # Neither this floor nor the known wire/provider capacity is a memory audit.
    wire = len(trace["offers"]) * FRAME_BYTES
    if 2 * wire + PROVIDER_BYTES > geometry["memory_bytes"]:
        raise ValueError("TCP known buffer capacities exceed plan memory")
    _render(trace)
    # make_frame uses only seed modulo 256. Deadlines are parsed and scored,
    # but do not alter the TCP producer's executed schedule or frame bytes.
    return dict(
        format="successor-tcp-effective-v1",
        window_ns=trace["window_ns"],
        frame_recipe="tcp-frame-257-v1",
        source_seed=trace["seed"] & 255,
        offers=[
            dict(
                id=row["id"],
                offer_ns=row["offer_ns"],
                frame_hex=bytes(
                    [row["id"]]
                    + [
                        (trace["seed"] + 67 * row["id"] + 31 * i + 13 * (i >> 4)) & 255
                        for i in range(1, FRAME_BYTES)
                    ]
                ).hex(),
            )
            for row in trace["offers"]
        ],
    )


def _preflight(
    plan, limits, ledger_pins, pins, captures, budget, controls, contrast, adapter
):
    if (
        type(controls) is not dict
        or set(controls) != {"cpu"}
        or type(controls["cpu"]) is not int
        or controls["cpu"] < 0
        or type(contrast) is not dict
        or contrast != CONTRAST
        or type(budget) is not int
        or budget <= 0
    ):
        raise ValueError("invalid TCP controls, contrast or budget")
    native_geometry.validate_plan(plan, limits, lambda p, b: _project(p, b, adapter))
    geometry, slots = plan["geometry"], plan["slots"]
    if geometry["placement"] != [controls["cpu"]]:
        raise ValueError("TCP placement differs from plan")
    if any(
        type(x) is not list or len(x) != len(slots)
        for x in (ledger_pins, pins, captures)
    ):
        raise ValueError("TCP slot coverage mismatch")
    cap = min(
        tcp_input_witness.MAX_CAPTURE_BYTES,
        geometry["file_bytes"],
        geometry["record_bytes"],
    )
    ledger_cap = min(tcp_input_witness.MAX_LEDGER_BYTES, cap)
    size, seen = 0, set()
    for slot, ledgers, pinned, captured in zip(
        slots, ledger_pins, pins, captures, strict=True
    ):
        for entry in (ledgers, pinned, captured):
            if type(entry) is not dict or any(
                type(entry.get(k)) is not type(slot[k]) or entry[k] != slot[k]
                for k in ("id", "coordinate", "order")
            ):
                raise ValueError("TCP slot identity mismatch")
        if (
            set(ledgers) != {"id", "coordinate", "order", "blocks"}
            or type(ledgers["blocks"]) is not list
            or len(ledgers["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("TCP ledger pin coverage mismatch")
        for block, pin in zip(slot["blocks"], ledgers["blocks"], strict=True):
            raw = _render(block["trace"])
            if (
                len(raw) > ledger_cap
                or type(pin) is not str
                or hashlib.sha256(raw).hexdigest() != pin
            ):
                raise ValueError("TCP ledger pin or byte bound mismatch")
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
                raise ValueError("TCP capture coverage mismatch")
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
                    raise ValueError("TCP capture pin, reuse or byte bound mismatch")
                seen.add(pin)
                size += len(raw)
        if size > budget:
            raise ValueError("TCP byte budget exceeded")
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
    native_blocks
):
    """Audit ordered TCP blocks using independently authenticated inputs."""
    plan, ledger_pins, pins, captures, controls, contrast = copy.deepcopy(
        (plan, ledger_pins, pins, captures, controls, contrast)
    )
    _preflight(
        plan, limits, ledger_pins, pins, captures, budget, controls, contrast, adapter
    )
    geometry = plan["geometry"]
    cap = min(
        tcp_input_witness.MAX_CAPTURE_BYTES,
        geometry["file_bytes"],
        geometry["record_bytes"],
    )
    ledger_cap = min(tcp_input_witness.MAX_LEDGER_BYTES, cap)
    output = []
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
                report = tcp_input_witness.inspect(
                    _render(block["trace"]),
                    ledger_pin,
                    raw,
                    pin,
                    max_ledger_bytes=ledger_cap,
                    max_capture_bytes=cap,
                    max_offers=geometry["offers_per_block"]["tcp"],
                    max_window_ns=geometry["measurement_ns"],
                    adapter=adapter,
                    native_blocks=native_blocks,
                    cpu=controls["cpu"],
                    arm=contrast[arm],
                )
                reports.append(dict(sha256=pin, replay=report))
            arms[arm] = reports
        unavailable = any(
            item["replay"].get("status") != "captured"
            or item["replay"].get("effective", {}).get("backend") != contrast[arm]
            for arm in ARMS
            for item in arms[arm]
        )
        output.append(
            dict(
                id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                arms=arms,
                comparison="unavailable" if unavailable else "not-scored",
            )
        )
    return dict(
        format="successor-tcp-arm-diagnostic-v1",
        phase=plan["phase"],
        cell=plan["cell"],
        slots=output,
    )
