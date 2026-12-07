"""Validate opt-in cancellation retention evidence against pinned input bytes.

This produces a run-scoped diagnostic only. It does not authenticate execution,
custody, class attribution, or completeness across blocks.
"""

import hashlib
import json

from pressure_replay import _expected_witness, _nonfinite, _object


def validate(wire, wire_sha256, capture_bytes, capture_sha256, cutoff_ns):
    if (
        type(wire) is not bytes
        or type(capture_bytes) is not bytes
        or len(wire) > 65536
        or len(capture_bytes) > 1048576
        or type(cutoff_ns) is not int
        or cutoff_ns <= 0
        or hashlib.sha256(wire).hexdigest() != wire_sha256
        or hashlib.sha256(capture_bytes).hexdigest() != capture_sha256
    ):
        raise ValueError("invalid input or capture pin")
    try:
        expected = _expected_witness(wire.decode("ascii"))
        capture = json.loads(
            capture_bytes, object_pairs_hook=_object, parse_constant=_nonfinite
        )
        if (
            expected["format"] != "cancel-successor-v1"
            or expected["cutoff_ns"] != cutoff_ns
            or expected["count"] != 18
            or len(expected["rows"]) != 18
            or any(
                row["id"] != i
                or row["kind"] != ("target" if i % 2 == 0 else "background")
                for i, row in enumerate(expected["rows"])
            )
            or capture["workload"] != "cancel"
            or json.dumps(expected, sort_keys=True)
            != json.dumps(capture["input_witness"], sort_keys=True)
        ):
            raise ValueError("cancellation input mismatch")
        witness = capture["retention_witness"]
        keys = {
            "format",
            "initial_ns",
            "initial_retained_bytes",
            "final_ns",
            "final_retained_bytes",
            "transitions",
        }
        if (
            type(witness) is not dict
            or set(witness) != keys
            or witness["format"] != "cancel-retention-v1"
        ):
            raise ValueError("invalid retention witness")
        if (
            any(type(witness[k]) is not int for k in keys - {"format", "transitions"})
            or witness["initial_retained_bytes"] != 0
            or witness["final_retained_bytes"] != 0
        ):
            raise ValueError("invalid retention boundaries")
        events = witness["transitions"]
        targets = [
            row["id"]
            for row in expected["rows"]
            if row["kind"] == "target" and row["offer_ns"] < cutoff_ns
        ]
        if (
            type(events) is not list
            or len(events) != 2 * len(targets)
            or witness["initial_ns"] > 0
            or witness["final_ns"] < cutoff_ns
        ):
            raise ValueError("incomplete retention chronology")
        previous = witness["initial_ns"]
        exact = False
        possible = False
        event_keys = {"id", "before_ns", "after_ns", "before_bytes", "after_bytes"}
        for index, target in enumerate(targets):
            pair = events[2 * index : 2 * index + 2]
            for event, before, after in zip(pair, (0, 64), (64, 0), strict=True):
                if (
                    type(event) is not dict
                    or set(event) != event_keys
                    or any(type(event[k]) is not int for k in event_keys)
                    or event["id"] != target
                    or event["before_bytes"] != before
                    or event["after_bytes"] != after
                    or event["before_ns"] < previous
                    or event["after_ns"] < event["before_ns"]
                ):
                    raise ValueError("invalid retention transition")
                previous = event["after_ns"]
            allocate, release = pair
            exact |= allocate["after_ns"] < cutoff_ns and release["before_ns"] > 0
            possible |= allocate["before_ns"] < cutoff_ns and release["after_ns"] >= 0
        if previous > witness["final_ns"]:
            raise ValueError("invalid final retention boundary")
        return 64 if exact else None if possible else 0
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
    ) as error:
        raise ValueError("malformed cancellation witness") from error
