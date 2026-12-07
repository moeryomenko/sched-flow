"""Bind pinned successor pressure capture bytes to a validated input witness.

Caller authenticates the capture digest, committed controls and adapter code.
This verifies neither custody nor execution identity, independent observations,
qualification, population floors, nor the exactness of sampled resources.
"""

import hashlib
import json

import memory_input
import shutdown_input


def _object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate capture member")
        result[key] = value
    return result


def _nonfinite(value):
    raise ValueError("non-finite capture value")


def _expected_witness(wire):
    lines = wire.splitlines()
    name, cutoff, seal, timeout, observers, count = lines[0].split()
    rows = []
    for line in lines[1:]:
        identity, offer, kind, argument, stop, pattern = line.split()
        rows.append(dict(id=int(identity), offer_ns=int(offer), kind=kind,
                         argument=int(argument), stop_ns=int(stop), pattern=int(pattern)))
    return dict(format=name, cutoff_ns=int(cutoff), seal_ns=int(seal),
                timeout_control=bool(int(timeout)), no_observers=bool(int(observers)),
                count=int(count), rows=rows)


def bind(trace, controls, capture_bytes, expected_sha256, *, pressure):
    """Return frozen reconciliation summary after exact witness and digest checks.

    pressure is the independently pinned frozen pressure module or its runpy
    dictionary. The caller supplies immutable raw capture bytes and authenticates
    their SHA-256 separately. No input is opened or workload run here.
    """
    if not isinstance(capture_bytes, bytes) or not isinstance(expected_sha256, str):
        raise ValueError("invalid capture pin")
    if hashlib.sha256(capture_bytes).hexdigest() != expected_sha256:
        raise ValueError("capture digest mismatch")
    try:
        fmt = trace["format"]
        if fmt == "successor-memory-input-v1":
            adapter, mode = memory_input, "memory"
        elif fmt == "successor-shutdown-input-v1":
            adapter, mode = shutdown_input, "shutdown"
        else:
            raise ValueError("unknown successor pressure input")
        adapter.validate(trace, **controls)
        witness = _expected_witness(adapter.wire(trace))
        capture = json.loads(capture_bytes, object_pairs_hook=_object, parse_constant=_nonfinite)
        if not isinstance(capture, dict) or capture.get("workload") != mode:
            raise ValueError("pressure workload mismatch")
        # JSON encoding distinguishes booleans from numeric substitutes.
        if json.dumps(capture.get("input_witness"), sort_keys=True) != json.dumps(witness, sort_keys=True):
            raise ValueError("native input witness mismatch")
        frozen_trace = {"version": 2, "mode": mode, "cutoff_ns": trace["cutoff_ns"],
                        "offers": trace["offers"]}
        reconcile = pressure["reconcile"] if isinstance(pressure, dict) else pressure.reconcile
        summary = reconcile(frozen_trace, capture)
        def natural(value):
            if type(value) is not int or value < 0:
                raise ValueError("invalid pressure observation")
            return value
        if mode == "memory":
            samples = capture["samples"]
            if not isinstance(samples, list) or not samples:
                raise ValueError("missing memory samples")
            charge = [natural(s["retained_bytes"]) + natural(s["reserved_bytes"]) for s in samples]
            retained = [natural(s["retained_bytes"]) for s in samples]
            if (max(charge) != natural(capture["peak_charge_bytes"]) or
                    max(retained) != natural(capture["peak_retained_bytes"]) or
                    max(charge) > natural(capture["retention_cap_bytes"])):
                raise ValueError("memory sampled charge mismatch")
            rss = [sample.get("process_rss_bytes") for sample in samples]
            for value in rss:
                if value is not None:
                    natural(value)
            incremental = (max(value for value in rss if value is not None) - rss[0]
                           if rss[0] is not None else None)
            if capture.get("incremental_sampled_process_rss_bytes") != incremental:
                raise ValueError("memory sampled RSS mismatch")
            rejected = [offer for offer, event in zip(trace["offers"], capture["events"], strict=True)
                        if event["status"] == "rejected"]
            if (any(offer["kind"] != "demand" for offer in rejected) or
                    natural(capture["capacity_rejections"]) != len(rejected)):
                raise ValueError("memory capacity observations disagree")
        else:
            quiescent, joined, reclaimed = (natural(capture[key]) for key in
                                             ("quiescent_ns", "joined_ns", "reclaimed_ns"))
            if not quiescent <= joined <= reclaimed:
                raise ValueError("invalid shutdown retirement chronology")
            natural(capture["reclamation"]["bytes_after_reclaim"])
        return summary
    except (KeyError, TypeError, IndexError, UnicodeError, json.JSONDecodeError) as error:
        raise ValueError("malformed successor pressure capture") from error
