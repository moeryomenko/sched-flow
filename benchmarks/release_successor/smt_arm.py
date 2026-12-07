"""Bounded diagnostic assembly of ordered successor scalar SMT arm captures.

The caller authenticates plan, pins, policies and limits independently. This
module establishes neither custody nor slot independence or qualification.
"""

import copy
import hashlib
import re

import native_geometry
import smt_block
import smt_payload

ARMS = ("fixed", "candidate")


def _project(plan, block):
    if type(block) is not dict or set(block) not in (
        {"controls"},
        {"controls", "mixed"},
    ):
        raise ValueError("invalid block descriptor")
    controls = block["controls"]
    if type(controls) is not dict:
        raise ValueError("invalid SMT controls")
    if controls.get("workload") == "mixed":
        if set(block) != {"controls", "mixed"}:
            raise ValueError("mixed graph commitment required")
        projection = smt_payload.project_mixed(controls, block["mixed"])
    else:
        if set(block) != {"controls"}:
            raise ValueError("unexpected mixed graph commitment")
        projection = smt_payload.project(controls)
    geometry = plan["geometry"]
    if (
        controls["warmup_ns"] != geometry["warmup_ns"]
        or controls["measurement_ns"] != geometry["measurement_ns"]
        or [p["primary"] for p in controls["cores"]] != geometry["placement"]
    ):
        raise ValueError("block geometry mismatch")
    schedule = projection["schedule"]
    if controls["workload"] == "mixed" and geometry["memory_bytes"] < 16 * 1024 * len(
        schedule["cores"]
    ):
        raise ValueError("mixed workload exceeds committed memory bound")
    first = (schedule["warmup_ns"] * schedule["rate"] + 999_999_999) // 1_000_000_000
    count = schedule["offers_per_core"]
    ves = (
        count * schedule["ves_percent"] // 100 - first * schedule["ves_percent"] // 100
    )
    cores = len(schedule["cores"])
    counts = {"ts": (count - first - ves) * cores, "ves": ves * cores}
    counts = {key: value for key, value in counts.items() if value}
    if counts != geometry["offers_per_block"]:
        raise ValueError("class offer geometry mismatch")
    # Seed is deliberately excluded from the slot-independence rejection key.
    del projection["controls"]["seed"]
    del projection["payload"]["seed"]
    return projection


def assemble(plan, limits, contrast, pins, captures, budget):
    """Replay pinned bytes in descriptor order, retaining distinct arm audits.

    pins and captures are ordered slot lists. Each entry has id, coordinate,
    order and arms; arms maps fixed/candidate to ordered digests or raw bytes.
    The independent budget bounds combined bytes and JSONL records across both
    arms before parsing. Per-block file and record byte limits are also checked.
    The caller must enforce trusted custody and independently authenticate all
    inputs, including exact policies and pins, before invoking this function.
    """
    plan, contrast, pins, captures = (
        copy.deepcopy(value) for value in (plan, contrast, pins, captures)
    )
    _preflight(plan, limits, contrast, pins, captures, budget)
    return _replay(plan, contrast, pins, captures)


def _preflight(plan, limits, contrast, pins, captures, budget):
    native_geometry.validate_plan(plan, limits, _project)
    if plan["cell"][0] != "saturated-smt":
        raise ValueError("unsupported family")
    if (
        type(contrast) is not dict
        or set(contrast) != set(ARMS)
        or set(contrast.values()) != {"fixed1", "fixed2"}
    ):
        raise ValueError("invalid independently approved contrast")
    if (
        type(budget) is not dict
        or set(budget) != {"bytes", "records"}
        or any(type(v) is not int or v <= 0 for v in budget.values())
    ):
        raise ValueError("invalid combined budget")
    if (
        type(pins) is not list
        or type(captures) is not list
        or len(pins) != len(plan["slots"])
        or len(captures) != len(plan["slots"])
    ):
        raise ValueError("slot coverage mismatch")
    size = records = 0
    seen = {}
    for slot, pinned, captured in zip(plan["slots"], pins, captures):
        for entry in (pinned, captured):
            if (
                type(entry) is not dict
                or set(entry) != {"id", "coordinate", "order", "arms"}
                or any(
                    entry[k] != slot[k] or type(entry[k]) is not type(slot[k])
                    for k in ("id", "coordinate", "order")
                )
                or type(entry["arms"]) is not dict
                or set(entry["arms"]) != set(ARMS)
            ):
                raise ValueError("slot identity mismatch")
            if any(
                type(entry["arms"][arm]) is not list
                or len(entry["arms"][arm]) != len(slot["blocks"])
                for arm in ARMS
            ):
                raise ValueError("block coverage mismatch")
        for i, block in enumerate(slot["blocks"]):
            if block["controls"]["policy"] != contrast["fixed"]:
                raise ValueError("descriptor policy mismatch")
            for arm in ARMS:
                raw, digest = captured["arms"][arm][i], pinned["arms"][arm][i]
                if (
                    type(raw) is not bytes
                    or not 0
                    < len(raw)
                    <= min(
                        plan["geometry"]["file_bytes"],
                        plan["geometry"]["record_bytes"],
                        smt_block.MAX_BYTES,
                    )
                    or type(digest) is not str
                    or re.fullmatch(r"[0-9a-f]{64}", digest) is None
                    or hashlib.sha256(raw).hexdigest() != digest
                ):
                    raise ValueError("capture pin or byte bound mismatch")
                if digest in seen and (
                    block["controls"]["workload"] == "mixed"
                    or seen[digest] != slot["id"]
                ):
                    raise ValueError("capture reused across slots or mixed blocks")
                seen[digest] = slot["id"]
                block_records = raw.count(b"\n")
                if (
                    b"\r" in raw
                    or not raw.endswith(b"\n")
                    or not 0 < block_records <= smt_block.MAX_RECORDS
                ):
                    raise ValueError("capture record bound mismatch")
                size += len(raw)
                records += block_records
                if size > budget["bytes"] or records > budget["records"]:
                    raise ValueError("combined capture budget exceeded")
    return size, records, frozenset(seen)


def _replay(plan, contrast, pins, captures):
    output = []
    for slot, pinned, captured in zip(plan["slots"], pins, captures):
        arms = {}
        for arm in ARMS:
            blocks, counts = [], {"ts": 0, "ves": 0}
            for i, descriptor in enumerate(slot["blocks"]):
                controls = copy.deepcopy(descriptor["controls"])
                controls["policy"] = contrast[arm]
                replay = smt_block.verified_block(
                    captured["arms"][arm][i],
                    pinned["arms"][arm][i],
                    controls,
                    (contrast[arm],),
                )
                payload = (
                    smt_payload.verify_mixed(replay, descriptor["mixed"])
                    if controls["workload"] == "mixed"
                    else smt_payload.verify(replay)
                )
                actual = {"ts": 0, "ves": 0}
                for core in payload["schedule"]["cores"]:
                    for cls in actual:
                        actual[cls] += core["counts"]["measurement"][cls]
                if {k: v for k, v in actual.items() if v} != plan["geometry"][
                    "offers_per_block"
                ]:
                    raise ValueError("audited class offers mismatch")
                for cls in counts:
                    counts[cls] += actual[cls]
                # Keep the audit but release the expanded per-offer rows before
                # retaining this block and beginning the next one.
                del replay["offers"]
                blocks.append(
                    {
                        "sha256": pinned["arms"][arm][i],
                        "replay": replay,
                        "payload": payload,
                    }
                )
            arms[arm] = {"blocks": blocks, "scheduled_measurement_offers": counts}
        output.append(
            {
                "id": slot["id"],
                "coordinate": slot["coordinate"],
                "order": slot["order"],
                "arms": arms,
            }
        )
    return {
        "format": "successor-smt-arm-diagnostic-v1",
        "phase": plan["phase"],
        "cell": plan["cell"],
        "slots": output,
    }
