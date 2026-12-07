"""Exact cancellation target ranks from independently pinned block evidence.

This diagnostic does not establish capture custody, observed arm order,
independent placement, phase boundaries, or release qualification. Callers
must independently authenticate the slot/arm, every pin, adapters and bounds.
"""

import copy
import json
from collections import Counter

import cancel_arm
import exact_ranks
from pressure_replay import _nonfinite, _object

PHASES = ("idle", "queued", "committed")
POLICIES = {"fixed": "cancel", "candidate": "retirement-first"}


def inspect(
    promised,
    blocks,
    *,
    slot_id,
    arm,
    phase,
    cutoff_ns,
    cpu,
    budget,
    pressure,
    native_policy,
    native_blocks,
    scratch_dir,
    max_samples,
    max_scratch_bytes,
    max_working_bytes,
):
    """Audit one slot/arm/phase and select the frozen cutoff population exactly.

    ``promised`` and ``blocks`` have the pinned cancel_arm.aggregate shape.
    No observations cross scopes. Callers authenticate identity, controls,
    expected ordinal coverage, pins, and the trusted frozen modules. Missing
    or tainted timing evidence produces an inconclusive result. Producer-lag
    quality failure retains diagnostic ranks but does not qualify them.
    An unavailable retention peak does not invalidate this timing population;
    it remains independently unavailable and this result does not qualify an arm.
    """
    if (
        type(slot_id) is not str
        or not slot_id
        or len(slot_id) > 256
        or type(arm) is not str
        or arm not in POLICIES
        or phase not in PHASES
        or scratch_dir is None
        or type(max_samples) is not int
        or not 0 <= max_samples <= exact_ranks.MAX_INT64
        or type(max_scratch_bytes) is not int
        or not 0 <= max_scratch_bytes <= exact_ranks.MAX_INT64
        or type(max_working_bytes) is not int
        or max_working_bytes < exact_ranks.MIN_WORKING_BYTES
    ):
        raise ValueError("invalid cancellation rank scope")
    scope = dict(slot=slot_id, arm=arm, phase=phase, source="stop-to-payload-return")
    scope_key = json.dumps(scope, sort_keys=True, separators=(",", ":"))
    if len(scope_key) > 256:
        raise ValueError("cancellation rank scope exceeds bound")
    # Bound input metadata and byte references before copying caller-owned
    # containers. Byte payloads are immutable and deepcopy preserves them.
    if (
        type(promised) is not list
        or type(blocks) is not list
        or not 0 < len(blocks) <= cancel_arm.MAX_BLOCKS
        or len(promised) != len(blocks)
        or type(budget) is not int
        or not 0 < budget <= cancel_arm.MAX_TOTAL_BYTES
    ):
        raise ValueError("invalid cancellation rank input bounds")
    size = 0
    for pin, block in zip(promised, blocks, strict=True):
        if (
            type(pin) is not dict
            or set(pin) != {"ordinal", "wire_sha256", "capture_sha256"}
            or type(pin["ordinal"]) is not int
            or any(
                type(pin[k]) is not str or len(pin[k]) != 64
                for k in ("wire_sha256", "capture_sha256")
            )
            or type(block) is not dict
            or set(block) != {"ordinal", "trace", "wire", "capture"}
            or type(block["ordinal"]) is not int
            or not cancel_arm._bounded_trace(block["trace"])
            or type(block["wire"]) is not bytes
            or type(block["capture"]) is not bytes
            or len(block["wire"]) > cancel_arm.MAX_WIRE_BYTES
            or len(block["capture"]) > cancel_arm.MAX_CAPTURE_BYTES
        ):
            raise ValueError("invalid bounded cancellation rank block")
        size += len(block["wire"]) + len(block["capture"])
        if size > budget:
            raise ValueError("cancellation rank byte budget exceeded")
    promised, blocks = copy.deepcopy((promised, blocks))
    # Audit every capture and its exact wire before deriving any observations.
    audit = cancel_arm.aggregate(
        promised,
        blocks,
        cutoff_ns=cutoff_ns,
        cpu=cpu,
        policy=POLICIES[arm],
        budget=budget,
        pressure=pressure,
        native_policy=native_policy,
        allow_repeated_wires=True,
        include_trace_loss=True,
    )
    reasons = []
    for block in audit["blocks"]:
        if block["trace_loss_count"] != 0:
            reasons.append("trace loss unavailable or nonzero")
        if not block["policy_exercised"]:
            reasons.append("policy not exercised")
        if block["dispositions"].get("unsubmitted") != 0:
            reasons.append("unsubmitted offers")
    if reasons:
        return dict(
            format="cancel-observed-ranks-v1",
            scope=scope,
            status="inconclusive",
            reasons=sorted(set(reasons)),
            distribution=None,
        )

    lag_observed, lag_late = Counter(), Counter()

    def observations():
        for block in blocks:
            trace = block["trace"]
            raw = json.loads(
                block["capture"], object_pairs_hook=_object, parse_constant=_nonfinite
            )
            rows = native_blocks.normalize("cancel", trace, raw)
            for offer, row in zip(trace["offers"], rows, strict=True):
                if offer["offer_ns"] < cutoff_ns:
                    observed = row.get("arrival", row["submit"])
                    if type(observed) is not int or observed < offer["offer_ns"]:
                        raise ValueError("missing or invalid producer timing")
                    lag_observed[row["population"]] += 1
                    lag_late[row["population"]] += (
                        observed - offer["offer_ns"] > 250_000
                    )
                # Frozen whole_arms.observe_rows uses planned arrival < cutoff,
                # and includes payload return at the cutoff itself.
                if (
                    offer["offer_ns"] < cutoff_ns
                    and row["population"] == phase
                    and row.get("payload_return") is not None
                    and row["payload_return"] <= cutoff_ns
                ):
                    stop, returned = row["stop"], row["payload_return"]
                    if (
                        type(stop) is not int
                        or type(returned) is not int
                        or stop < 0
                        or returned < stop
                    ):
                        raise ValueError("invalid audited cancellation timing")
                    yield returned - stop

    try:
        distribution = exact_ranks.select(
            scope_key,
            observations(),
            scratch_dir=scratch_dir,
            max_samples=max_samples,
            max_scratch_bytes=max_scratch_bytes,
            max_working_bytes=max_working_bytes,
        )
    except (KeyError, TypeError, IndexError, json.JSONDecodeError) as error:
        raise ValueError("malformed normalized cancellation timing") from error
    if any(100 * lag_late[kind] > count for kind, count in lag_observed.items()) or (
        100 * sum(lag_late.values()) > sum(lag_observed.values())
    ):
        return dict(
            format="cancel-observed-ranks-v1",
            scope=scope,
            status="inconclusive",
            reasons=["producer-lag-p99"],
            distribution=distribution,
        )
    return dict(
        format="cancel-observed-ranks-v1",
        scope=scope,
        status=(
            "observed" if distribution["p99"] is not None else "insufficient-population"
        ),
        reasons=[],
        distribution=distribution,
    )
