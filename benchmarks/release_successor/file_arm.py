"""Ordered paired FILE diagnostics without custody or release authority.

The FILE source recipe, low 24-bit seed and logical block coordinates
uniquely specify all source words, without materializing the full workload. Pinned full ledgers retain native operation deadlines.
Memory and scratch checks cover necessary arena and fixture capacities only;
they do not establish peak resource usage or process, phase, or custody claims.
"""

import copy
import hashlib
import json
import re

import native_geometry
import file_input_witness
import file_retention

ARMS = ("fixed", "candidate")
CONTRAST = {"fixed": "fixed", "candidate": "wait-for-offer"}
BLOCK_BYTES = 4096
WORDS_PER_BLOCK = 1024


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
        raise ValueError("FILE ledger cannot be rendered") from error


def _project(plan, block, adapter):
    if (
        type(block) is not dict
        or set(block) != {"trace"}
        or type(block["trace"]) is not dict
        or plan["cell"][0] != "file"
    ):
        raise ValueError("invalid FILE block")
    trace = block["trace"]
    adapter["validate_ledger"](trace)
    geometry = plan["geometry"]
    if (
        trace["kind"] != "file"
        or trace["window_ns"] != geometry["measurement_ns"]
        or geometry["offers_per_block"] != {"file": len(trace["offers"])}
    ):
        raise ValueError("FILE geometry differs from ledger")
    # The two managed arena buffers and two disposable files are necessary
    # capacities, not a complete memory or scratch usage observation.
    if (
        2 * BLOCK_BYTES > geometry["memory_bytes"]
        or 2 * len(trace["offers"]) * BLOCK_BYTES > geometry["scratch_bytes"]
    ):
        raise ValueError("FILE known capacities exceed plan bounds")
    _render(trace)
    seed = trace["seed"] & 0xFFFFFF
    return dict(
        format="successor-file-effective-v1",
        window_ns=trace["window_ns"],
        source_recipe="file-affine-f32-v1",
        source_seed=seed,
        offers=[
            dict(
                id=row["id"],
                offer_ns=row["offer_ns"],
                deadline_ns=row["deadline_ns"],
                first_source_word=(row["id"] * WORDS_PER_BLOCK * 0x9E3779 + seed)
                & 0xFFFFFF,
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
        raise ValueError("invalid FILE controls, contrast or budget")
    native_geometry.validate_plan(plan, limits, lambda p, b: _project(p, b, adapter))
    geometry, slots = plan["geometry"], plan["slots"]
    if geometry["placement"] != [controls["cpu"]]:
        raise ValueError("FILE placement differs from plan")
    if any(
        type(x) is not list or len(x) != len(slots)
        for x in (ledger_pins, pins, captures)
    ):
        raise ValueError("FILE slot coverage mismatch")
    cap = min(
        file_input_witness.MAX_CAPTURE_BYTES,
        geometry["file_bytes"],
        geometry["record_bytes"],
    )
    ledger_cap = min(file_input_witness.MAX_LEDGER_BYTES, cap)
    size, seen = 0, set()
    for slot, ledgers, pinned, captured in zip(
        slots, ledger_pins, pins, captures, strict=True
    ):
        for entry in (ledgers, pinned, captured):
            if type(entry) is not dict or any(
                type(entry.get(k)) is not type(slot[k]) or entry[k] != slot[k]
                for k in ("id", "coordinate", "order")
            ):
                raise ValueError("FILE slot identity mismatch")
        if (
            set(ledgers) != {"id", "coordinate", "order", "blocks"}
            or type(ledgers["blocks"]) is not list
            or len(ledgers["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("FILE ledger pin coverage mismatch")
        for block, pin in zip(slot["blocks"], ledgers["blocks"], strict=True):
            raw = _render(block["trace"])
            if (
                len(raw) > ledger_cap
                or type(pin) is not str
                or hashlib.sha256(raw).hexdigest() != pin
            ):
                raise ValueError("FILE ledger pin or byte bound mismatch")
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
                raise ValueError("FILE capture coverage mismatch")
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
                    raise ValueError("FILE capture pin, reuse or byte bound mismatch")
                seen.add(pin)
                size += len(raw)
        if size > budget:
            raise ValueError("FILE byte budget exceeded")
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
    retention=False,
):
    """Audit pinned FILE blocks; optional retention remains run-scoped."""
    if type(retention) is not bool:
        raise ValueError("invalid FILE retention option")
    plan, ledger_pins, pins, captures, controls, contrast = copy.deepcopy(
        (plan, ledger_pins, pins, captures, controls, contrast)
    )
    _preflight(
        plan, limits, ledger_pins, pins, captures, budget, controls, contrast, adapter
    )
    geometry = plan["geometry"]
    cap = min(
        file_input_witness.MAX_CAPTURE_BYTES,
        geometry["file_bytes"],
        geometry["record_bytes"],
    )
    ledger_cap = min(file_input_witness.MAX_LEDGER_BYTES, cap)
    output = []
    for slot, ledgers, pinned, captured in zip(
        plan["slots"], ledger_pins, pins, captures, strict=True
    ):
        arms = {}
        retention_arms = {}
        for arm in ARMS:
            reports = []
            peaks = []
            for block, ledger_pin, raw, pin in zip(
                slot["blocks"],
                ledgers["blocks"],
                captured["arms"][arm],
                pinned["arms"][arm],
                strict=True,
            ):
                report = file_input_witness.inspect(
                    _render(block["trace"]),
                    ledger_pin,
                    raw,
                    pin,
                    max_ledger_bytes=ledger_cap,
                    max_capture_bytes=cap,
                    max_offers=geometry["offers_per_block"]["file"],
                    max_window_ns=geometry["measurement_ns"],
                    adapter=adapter,
                    native_blocks=native_blocks,
                    cpu=controls["cpu"],
                    arm=contrast[arm],
                )
                decoded = native_blocks.read_json(raw, strict_numbers=True)
                stages = decoded.get("file_stages") if type(decoded) is dict else None
                if retention:
                    peak = None
                    if type(decoded) is dict and "retention_witness" in decoded:
                        evidence = file_retention._inspect_audited(
                            block["trace"], decoded, geometry["measurement_ns"]
                        )
                        peak = evidence["peak_retained_bytes"]
                    peaks.append(peak)
                complete = (
                    type(stages) is list
                    and len(stages) == len(block["trace"]["offers"])
                    and all(
                        type(stage) is dict and stage.get("readback_verified") is True
                        for stage in stages
                    )
                )
                reports.append(
                    dict(sha256=pin, replay=report, sink_readback_complete=complete)
                )
            arms[arm] = reports
            if retention:
                retention_arms[arm] = dict(
                    exact_blocks=sum(peak is not None for peak in peaks),
                    blocks=len(peaks),
                    peak_retained_bytes=(
                        max(peaks) if all(peak is not None for peak in peaks) else None
                    ),
                )
        unavailable = any(
            item["replay"].get("status") != "captured"
            or item["replay"].get("effective", {}).get("mailbox")
            != ("yield-poll" if arm == "fixed" else "wait-for-offer")
            or item["sink_readback_complete"] is not True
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
                **(
                    {
                        "retention": {
                            "format": "file-arm-retention-diagnostic-v1",
                            "cutoff_ns": geometry["measurement_ns"],
                            "arms": retention_arms,
                        }
                    }
                    if retention
                    else {}
                ),
            )
        )
    return dict(
        format="successor-file-arm-diagnostic-v1",
        phase=plan["phase"],
        cell=plan["cell"],
        slots=output,
    )
