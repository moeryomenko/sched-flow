"""Exact, pinned shutdown lifecycle ranks for one diagnostic slot and arm.

This does not authenticate custody, establish process ordering or qualify a
release population. Callers independently authenticate plans, pins and code.
The 4096-block input cap is below the frozen 10,000 lifecycle p99 floor.
"""

import copy
import hashlib
import json
from collections import Counter

import exact_ranks
import pressure_arm
import pressure_replay
import shutdown_input

MAX_TOTAL_BYTES = 64 * 1024 * 1024
MAX_BLOCKS = 4096


def inspect(
    plan,
    limits,
    ledger_pins,
    pins,
    captures,
    budget,
    policy_controls,
    *,
    slot_id,
    arm,
    pressure,
    native_blocks,
    native_policy,
    scratch_dir,
    max_samples,
    max_scratch_bytes,
    max_working_bytes
):
    """Audit complete ordered block coverage then rank seal-to-quiescence times.

    ``ledger_pins`` is an independent ordered slot list with identity fields
    and SHA-256 pins of the canonical successor wire for each block. No scope
    is pooled. One timed-out block vetoes the entire selected distribution.
    """
    if (
        type(slot_id) is not str
        or not slot_id
        or len(slot_id) > 128
        or type(arm) is not str
        or arm not in pressure_arm.ARMS
        or type(budget) is not int
        or not 0 < budget <= MAX_TOTAL_BYTES
        or scratch_dir is None
        or type(max_samples) is not int
        or not 0 <= max_samples <= exact_ranks.MAX_INT64
        or type(max_scratch_bytes) is not int
        or not 0 <= max_scratch_bytes <= exact_ranks.MAX_INT64
        or type(max_working_bytes) is not int
        or max_working_bytes < exact_ranks.MIN_WORKING_BYTES
    ):
        raise ValueError("invalid shutdown lifecycle scope or resource bound")
    # First constrain caller-owned containers before making an immutable-byte
    # preserving snapshot. Recheck the snapshot before parsing any capture.
    try:
        slots = plan["slots"]
        blocks = plan["geometry"]["blocks"]
        if (
            plan["cell"][0] != "shutdown"
            or type(slots) is not list
            or not 0 < len(slots) <= MAX_BLOCKS
            or type(blocks) is not int
            or not 0 < blocks <= MAX_BLOCKS
            or len(slots) * blocks > MAX_BLOCKS
            or type(ledger_pins) is not list
            or len(ledger_pins) != len(slots)
        ):
            raise ValueError("invalid shutdown lifecycle plan bound")
        pressure_arm._preflight(plan, limits, pins, captures, budget, policy_controls)
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed shutdown lifecycle plan") from error
    plan, limits, ledger_pins, pins, captures, policy_controls = copy.deepcopy(
        (plan, limits, ledger_pins, pins, captures, policy_controls)
    )
    pressure_arm._preflight(plan, limits, pins, captures, budget, policy_controls)
    selected = None
    for slot, ledgers, pinned, captured in zip(
        plan["slots"], ledger_pins, pins, captures, strict=True
    ):
        if (
            type(ledgers) is not dict
            or set(ledgers) != {"id", "coordinate", "order", "blocks"}
            or any(
                type(ledgers[k]) is not type(slot[k]) or ledgers[k] != slot[k]
                for k in ("id", "coordinate", "order")
            )
            or type(ledgers["blocks"]) is not list
            or len(ledgers["blocks"]) != len(slot["blocks"])
        ):
            raise ValueError("shutdown ledger pin coverage mismatch")
        for block, pin in zip(slot["blocks"], ledgers["blocks"], strict=True):
            wire = shutdown_input.wire(block["trace"]).encode("ascii")
            if type(pin) is not str or hashlib.sha256(wire).hexdigest() != pin:
                raise ValueError("shutdown ledger pin mismatch")
        if slot["id"] == slot_id:
            if selected is not None:
                raise ValueError("duplicate shutdown slot")
            selected = (slot, pinned, captured)
    if selected is None:
        raise ValueError("shutdown slot not committed")
    slot, pinned, captured = selected
    scope = dict(slot=slot_id, arm=arm, source="seal-start-to-quiescence")
    scope_key = json.dumps(scope, sort_keys=True, separators=(",", ":"))
    if len(scope_key) > 256:
        raise ValueError("shutdown lifecycle scope exceeds bound")
    if len(set(pinned["arms"][arm])) != len(pinned["arms"][arm]):
        raise ValueError("shutdown lifecycle capture reused within scope")
    samples, reasons = [], set()
    hard_timeout = False
    lag_total, lag_late = Counter(), Counter()
    for block, raw, pin in zip(
        slot["blocks"], captured["arms"][arm], pinned["arms"][arm], strict=True
    ):
        sample, block_reasons, timed_out, observed, late = _observe(
            block,
            raw,
            pin,
            plan["cell"][2],
            arm,
            policy_controls,
            pressure=pressure,
            native_blocks=native_blocks,
            native_policy=native_policy,
        )
        reasons.update(block_reasons)
        hard_timeout |= timed_out
        lag_total.update(observed)
        lag_late.update(late)
        if sample is not None:
            samples.append(sample)
    if any(100 * lag_late[k] > n for k, n in lag_total.items()):
        reasons.add("producer-lag-p99")
    report = dict(
        format="shutdown-lifecycle-ranks-v1",
        scope=scope,
        status="hard-failure" if hard_timeout else "inconclusive",
        reasons=sorted(reasons),
        distribution=None,
    )
    if reasons:
        return report
    distribution = exact_ranks.select(
        scope_key,
        iter(samples),
        scratch_dir=scratch_dir,
        max_samples=max_samples,
        max_scratch_bytes=max_scratch_bytes,
        max_working_bytes=max_working_bytes,
    )
    report["distribution"] = distribution
    report["status"] = (
        "observed" if distribution["p99"] is not None else "insufficient-population"
    )
    return report


def _observe(
    block,
    raw,
    pin,
    load,
    arm,
    policy_controls,
    *,
    pressure,
    native_blocks,
    native_policy
):
    """Audit and extract one shutdown lifecycle without retaining raw bytes."""
    reasons, lag_total, lag_late = set(), Counter(), Counter()
    hard_timeout = False
    trace = block["trace"]
    audit = pressure_replay.bind(
        trace,
        pressure_arm._controls(trace, "shutdown", load),
        raw,
        pin,
        pressure=pressure,
        native_blocks=native_blocks,
        native_policy=native_policy,
        contrast=dict(version=1, arm=arm, controls=policy_controls),
        include_populations=True,
    )
    capture = json.loads(
        raw,
        object_pairs_hook=pressure_replay._object,
        parse_constant=pressure_replay._nonfinite,
    )
    if type(capture.get("lost_records")) is not int or capture["lost_records"] != 0:
        reasons.add("trace loss unavailable or nonzero")
    if audit["policy_contrast"]["exercised"] is not True:
        reasons.add("policy not exercised")
    if audit["populations"].get("unsubmitted", 0) != 0:
        reasons.add("unsubmitted offers")
    if capture["timed_out"] is True:
        hard_timeout = True
        sample = None
        reasons.add("shutdown timed out before quiescence")
    else:
        seal, quiet = capture["seal_start_ns"], capture["quiescent_ns"]
        if type(seal) is not int or type(quiet) is not int or not 0 <= seal <= quiet:
            raise ValueError("invalid audited lifecycle timestamp")
        sample = quiet - seal
    frozen_trace = dict(
        version=2,
        mode="shutdown",
        cutoff_ns=trace["cutoff_ns"],
        offers=trace["offers"],
    )
    normalize = (
        native_blocks["normalize"]
        if isinstance(native_blocks, dict)
        else native_blocks.normalize
    )
    for offer, row in zip(
        trace["offers"], normalize("shutdown", frozen_trace, capture), strict=True
    ):
        if offer["offer_ns"] < trace["cutoff_ns"]:
            arrival = row.get("arrival", row["submit"])
            if arrival is not None:
                if type(arrival) is not int or arrival < offer["offer_ns"]:
                    raise ValueError("invalid shutdown producer timing")
                lag_total[row["population"]] += 1
                lag_late[row["population"]] += arrival - offer["offer_ns"] > 250000

    return sample, reasons, hard_timeout, lag_total, lag_late
