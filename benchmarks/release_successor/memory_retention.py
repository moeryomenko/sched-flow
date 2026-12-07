"""Pinned native memory hard-ceiling evidence for one run and cutoff.

The producer owns all leases on one thread. An accepted demand materializes
its lease before finish_ns and retains it through that offer's root snapshot.
Only a complete audited cap-reaching transition before cutoff proves the peak;
lower observed maxima are unavailable. Trace-loss or policy quality remains a
separate concern; this is not a class, scored-arm or release claim.
"""

import copy
import hashlib
import json
import re

import memory_input
import pressure_replay

MAX_CAPTURE_BYTES = 16 * 1024 * 1024
MAX_WIRE_BYTES = 65536
UNIT_BYTES = 512 * 1024
CAP_BYTES = 6 * UNIT_BYTES


def inspect(
    trace,
    wire,
    wire_sha256,
    capture_bytes,
    capture_sha256,
    *,
    cutoff_ns,
    arm,
    policy_controls,
    pressure,
    native_blocks,
    native_policy
):
    """Audit pinned successor input and observed root transitions for one run."""
    if (
        type(wire) is not bytes
        or not 0 < len(wire) <= MAX_WIRE_BYTES
        or type(capture_bytes) is not bytes
        or not 0 < len(capture_bytes) <= MAX_CAPTURE_BYTES
        or any(
            type(pin) is not str or re.fullmatch(r"[0-9a-f]{64}", pin) is None
            for pin in (wire_sha256, capture_sha256)
        )
        or hashlib.sha256(wire).hexdigest() != wire_sha256
        or hashlib.sha256(capture_bytes).hexdigest() != capture_sha256
        or type(cutoff_ns) is not int
        or cutoff_ns <= 0
        or type(arm) is not str
        or arm not in ("fixed", "candidate")
    ):
        raise ValueError("invalid memory retention scope or pin")
    try:
        if (
            type(trace) is not dict
            or set(trace) != memory_input._FIELDS
            or type(trace["offers"]) is not list
            or len(trace["offers"]) != 18
        ):
            raise ValueError("invalid bounded memory trace")
        memory_input.validate(
            trace,
            load=trace["load"],
            cutoff_ns=cutoff_ns,
            no_observers=trace["no_observers"],
        )
        trace, policy_controls = copy.deepcopy((trace, policy_controls))
        if memory_input.wire(trace).encode("ascii") != wire:
            raise ValueError("memory wire pin differs from trace")
        controls = dict(
            load=trace["load"], cutoff_ns=cutoff_ns, no_observers=trace["no_observers"]
        )
        report = pressure_replay.bind(
            trace,
            controls,
            capture_bytes,
            capture_sha256,
            pressure=pressure,
            native_blocks=native_blocks,
            native_policy=native_policy,
            contrast=dict(version=1, arm=arm, controls=policy_controls),
        )
        raw = json.loads(
            capture_bytes,
            object_pairs_hook=pressure_replay._object,
            parse_constant=pressure_replay._nonfinite,
        )
        return _inspect_audited(trace, raw, cutoff_ns, arm, report)
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
    ) as error:
        raise ValueError("malformed memory retention capture") from error


def _inspect_audited(trace, raw, cutoff_ns, arm, report):
    """Use a pinned trace and raw capture already audited by pressure_replay."""
    try:
        samples, events = raw["samples"], raw["events"]
        if (
            raw["unit_bytes"] != UNIT_BYTES
            or raw["retention_cap_bytes"] != CAP_BYTES
            or type(samples) is not list
            or type(events) is not list
            or len(events) != 18
        ):
            raise ValueError("memory retention geometry mismatch")
        stopped = False
        for event in events:
            if event["status"] == "unsubmitted":
                stopped = True
            elif stopped:
                raise ValueError("memory submissions resume after producer stop")
        submitted = [
            (offer, event)
            for offer, event in zip(trace["offers"], events, strict=True)
            if event["status"] != "unsubmitted"
        ]
        if len(samples) != len(submitted) + 2:
            raise ValueError("incomplete memory sample coverage")
        initial, final = samples[0], samples[-1]
        if (
            initial["id"] is not None
            or final["id"] is not None
            or any(
                type(row[key]) is not int or row[key] != 0
                for row in (initial, final)
                for key in ("retained_bytes", "reserved_bytes")
            )
            or type(initial["sample_ns"]) is not int
            or type(final["sample_ns"]) is not int
            or initial["sample_ns"] < 0
        ):
            raise ValueError("invalid memory retention boundaries")
        previous = initial["sample_ns"]
        held = set()
        exact = False
        for (offer, event), sample in zip(submitted, samples[1:-1], strict=True):
            if (
                type(sample) is not dict
                or type(sample["id"]) is not int
                or sample["id"] != offer["id"]
                or type(sample["sample_ns"]) is not int
                or type(sample["retained_bytes"]) is not int
                or type(sample["reserved_bytes"]) is not int
                or sample["reserved_bytes"] != 0
                or event["submit_ns"] < previous
            ):
                raise ValueError("invalid memory sample identity or chronology")
            accepted = event["status"] == "accepted"
            terminal = event["finish_ns"] if accepted else event["decision_ns"]
            if (
                type(terminal) is not int
                or terminal < 0
                or sample["sample_ns"] < terminal
            ):
                raise ValueError("memory sample precedes operation completion")
            unit = offer["unit"]
            if offer["kind"] == "demand":
                if unit in held:
                    raise ValueError("memory demand duplicates held lease")
                if accepted:
                    held.add(unit)
                    if sample["reserved_before_materialize_bytes"] != UNIT_BYTES:
                        raise ValueError("missing memory materialization charge")
                elif len(held) * UNIT_BYTES != CAP_BYTES:
                    raise ValueError("memory demand rejected below cap")
            else:
                if not accepted or unit not in held:
                    raise ValueError("memory return lacks held lease")
                held.remove(unit)
            if (offer["kind"] != "demand" or not accepted) and sample[
                "reserved_before_materialize_bytes"
            ] is not None:
                raise ValueError("unexpected memory reservation charge")
            if sample["retained_bytes"] != len(held) * UNIT_BYTES:
                raise ValueError("memory root snapshot differs from lease transitions")
            if (
                offer["kind"] == "demand"
                and accepted
                and terminal < cutoff_ns
                and sample["retained_bytes"] == CAP_BYTES
            ):
                exact = True
            previous = sample["sample_ns"]
        if final["sample_ns"] < previous:
            raise ValueError("memory cleanup sample precedes operations")
        return dict(
            format="memory-retention-ceiling-diagnostic-v1",
            cutoff_ns=cutoff_ns,
            arm=arm,
            peak_retained_bytes=CAP_BYTES if exact else None,
            policy_exercised=report["policy_contrast"]["exercised"],
        )
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
    ) as error:
        raise ValueError("malformed memory retention capture") from error
