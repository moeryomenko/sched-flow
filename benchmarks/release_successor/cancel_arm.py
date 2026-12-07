"""Bounded cancellation block aggregation, without qualification authority.

The caller authenticates the promised ordinals, digests, controls and modules.
This does not prove custody, phase boundaries, arm identity or class attribution.
"""

import hashlib
import json
import re

import cancel_retention
from pressure_replay import _nonfinite, _object

MAX_BLOCKS = 4096
MAX_TOTAL_BYTES = 64 * 1024 * 1024
MAX_WIRE_BYTES = 65536
MAX_CAPTURE_BYTES = 1048576


def _fn(module, name):
    return module[name] if isinstance(module, dict) else getattr(module, name)


def _bounded_trace(trace):
    if type(trace) is not dict or len(trace) > 16:
        return False
    rows = trace.get("offers")
    if type(rows) is not list or len(rows) != 18:
        return False

    def scalar(value):
        return (
            value is None
            or type(value) is bool
            or (type(value) is int and value.bit_length() <= 64)
            or (type(value) is str and len(value) <= 64)
        )

    return all(
        type(key) is str and len(key) <= 64 and (key == "offers" or scalar(value))
        for key, value in trace.items()
    ) and all(
        type(row) is dict
        and len(row) <= 8
        and all(
            type(key) is str and len(key) <= 64 and scalar(value)
            for key, value in row.items()
        )
        for row in rows
    )


def aggregate(
    promised,
    blocks,
    *,
    cutoff_ns,
    cpu,
    policy,
    budget,
    pressure,
    native_policy,
    allow_repeated_wires=False,
    include_trace_loss=False
):
    """Audit each pinned ordinal and return an exact peak only for complete coverage.

    ``promised`` is the independently authenticated ordered commitment of
    ordinal, wire digest, and capture digest. ``blocks`` supplies those ordered
    artifacts plus the canonical frozen development trace. Both adapters must
    be pinned by the caller. A None block peak is an ambiguous observation.
    """
    if (
        type(promised) is not list
        or not 0 < len(promised) <= MAX_BLOCKS
        or type(blocks) is not list
        or len(blocks) != len(promised)
        or type(cutoff_ns) is not int
        or cutoff_ns <= 0
        or type(cpu) is not int
        or cpu < 0
        or policy not in ("cancel", "retirement-first")
        or type(allow_repeated_wires) is not bool
        or type(include_trace_loss) is not bool
        or type(budget) is not int
        or not 0 < budget <= MAX_TOTAL_BYTES
    ):
        raise ValueError("invalid cancellation block commitment")

    # Bound and authenticate every byte string before parsing any block.
    seen_wire, seen_capture = set(), set()
    size = 0
    for ordinal, (pin, block) in enumerate(zip(promised, blocks, strict=True)):
        if (
            type(pin) is not dict
            or set(pin) != {"ordinal", "wire_sha256", "capture_sha256"}
            or type(block) is not dict
            or set(block) != {"ordinal", "trace", "wire", "capture"}
            or type(pin["ordinal"]) is not int
            or pin["ordinal"] != ordinal
            or type(block["ordinal"]) is not int
            or block["ordinal"] != ordinal
            or not _bounded_trace(block["trace"])
        ):
            raise ValueError("cancellation ordinal coverage mismatch")
        for field, digest_key, maximum, seen in (
            ("wire", "wire_sha256", MAX_WIRE_BYTES, seen_wire),
            ("capture", "capture_sha256", MAX_CAPTURE_BYTES, seen_capture),
        ):
            data, digest = block[field], pin[digest_key]
            if (
                type(data) is not bytes
                or not 0 < len(data) <= maximum
                or type(digest) is not str
                or re.fullmatch(r"[0-9a-f]{64}", digest) is None
                or hashlib.sha256(data).hexdigest() != digest
                or (digest in seen and (field != "wire" or not allow_repeated_wires))
            ):
                raise ValueError("invalid or duplicate cancellation artifact")
            seen.add(digest)
            size += len(data)
            if size > budget:
                raise ValueError("cancellation byte budget exceeded")

    results = []
    for pin, block in zip(promised, blocks, strict=True):
        trace = block["trace"]
        try:
            if trace["mode"] != "cancel" or trace["cutoff_ns"] != cutoff_ns:
                raise ValueError("cancellation cutoff or mode mismatch")
            frozen_wire = _fn(pressure, "native_input")(trace).encode("ascii")
            if not frozen_wire.startswith(b"cancel ") or block["wire"] != (
                b"cancel-successor-v1 " + frozen_wire[len(b"cancel ") :]
            ):
                raise ValueError("wire does not match canonical cancellation trace")
            peak = cancel_retention.validate(
                block["wire"],
                pin["wire_sha256"],
                block["capture"],
                pin["capture_sha256"],
                cutoff_ns,
            )
            raw = json.loads(
                block["capture"], object_pairs_hook=_object, parse_constant=_nonfinite
            )
            loss_count = raw.get("lost_records")
            if (
                include_trace_loss
                and loss_count is not None
                and (type(loss_count) is not int or loss_count < 0)
            ):
                raise ValueError("invalid cancellation trace loss count")
            summary = _fn(pressure, "reconcile")(trace, raw)
            phases = _fn(native_policy, "cancel_phases")(trace, raw)
            effective, limits, exercised = _fn(native_policy, "inspect_policy")(
                "cancel", trace, raw, {"cpu": cpu, "policy_evidence_version": 1}, policy
            )
            results.append(
                dict(
                    ordinal=pin["ordinal"],
                    peak_retained_bytes=peak,
                    phase_counts=phases,
                    dispositions=summary,
                    policy_exercised=exercised,
                    **({"trace_loss_count": loss_count} if include_trace_loss else {}),
                    effective=effective,
                    limits=limits,
                )
            )
        except (
            KeyError,
            TypeError,
            IndexError,
            UnicodeError,
            json.JSONDecodeError,
        ) as error:
            raise ValueError("malformed cancellation block") from error
    exact = all(result["peak_retained_bytes"] is not None for result in results)
    return dict(
        format="cancel-block-retention-diagnostic-v1",
        cutoff_ns=cutoff_ns,
        cpu=cpu,
        policy=policy,
        blocks=results,
        exact_blocks=sum(
            result["peak_retained_bytes"] is not None for result in results
        ),
        peak_retained_bytes=(
            max(result["peak_retained_bytes"] for result in results) if exact else None
        ),
    )
