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
        rows.append(
            dict(
                id=int(identity),
                offer_ns=int(offer),
                kind=kind,
                argument=int(argument),
                stop_ns=int(stop),
                pattern=int(pattern),
            )
        )
    return dict(
        format=name,
        cutoff_ns=int(cutoff),
        seal_ns=int(seal),
        timeout_control=bool(int(timeout)),
        no_observers=bool(int(observers)),
        count=int(count),
        rows=rows,
    )


def bind(
    trace,
    controls,
    capture_bytes,
    expected_sha256,
    *,
    pressure,
    native_blocks,
    native_policy,
    contrast=None,
    include_populations=False
):
    """Return frozen reconciliation summary after exact witness and digest checks.

    pressure, native_blocks and native_policy are independently pinned frozen
    modules or their runpy dictionaries. The caller supplies immutable raw capture bytes and authenticates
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
        capture = json.loads(
            capture_bytes, object_pairs_hook=_object, parse_constant=_nonfinite
        )
        if not isinstance(capture, dict) or capture.get("workload") != mode:
            raise ValueError("pressure workload mismatch")
        # JSON encoding distinguishes booleans from numeric substitutes.
        if json.dumps(capture.get("input_witness"), sort_keys=True) != json.dumps(
            witness, sort_keys=True
        ):
            raise ValueError("native input witness mismatch")
        frozen_trace = {
            "version": 2,
            "mode": mode,
            "cutoff_ns": trace["cutoff_ns"],
            "offers": trace["offers"],
        }
        reconcile = (
            pressure["reconcile"] if isinstance(pressure, dict) else pressure.reconcile
        )
        summary = reconcile(frozen_trace, capture)
        resources = (
            native_blocks["pressure_resources"]
            if isinstance(native_blocks, dict)
            else native_blocks.pressure_resources
        )
        resources(mode, capture)
        if "run_cpu_witness" in capture:
            witness = capture["run_cpu_witness"]
            keys = {
                "format",
                "quantum_ns",
                "before_user_us",
                "before_system_us",
                "after_user_us",
                "after_system_us",
            }
            if (
                mode != "shutdown"
                or type(witness) is not dict
                or set(witness) != keys
                or witness["format"] != "shutdown-rusage-self-v1"
                or type(witness["quantum_ns"]) is not int
                or witness["quantum_ns"] != 1000
                or any(
                    type(witness[k]) is not int or witness[k] < 0
                    for k in keys - {"format"}
                )
                or witness["after_user_us"] < witness["before_user_us"]
                or witness["after_system_us"] < witness["before_system_us"]
            ):
                raise ValueError("invalid shutdown CPU witness")
            cpu_ns = 1000 * (
                witness["after_user_us"]
                - witness["before_user_us"]
                + witness["after_system_us"]
                - witness["before_system_us"]
            )
            summary = dict(summary, run_cpu_ns=cpu_ns)
        if mode == "shutdown":
            chronology = (
                native_policy["shutdown_chronology"]
                if isinstance(native_policy, dict)
                else native_policy.shutdown_chronology
            )
            chronology(trace, capture)
        if contrast is not None:
            if not isinstance(contrast, dict) or set(contrast) != {
                "version",
                "arm",
                "controls",
            }:
                raise ValueError("invalid pressure contrast request")
            if type(contrast["version"]) is not int or contrast["version"] != 1:
                raise ValueError("invalid pressure contrast version")
            arm = contrast["arm"]
            if arm not in ("fixed", "candidate") or not isinstance(
                contrast["controls"], dict
            ):
                raise ValueError("invalid pressure contrast arm or controls")
            policy_controls = contrast["controls"]
            if (
                policy_controls.get("policy_evidence_version") != 1
                or type(policy_controls.get("policy_evidence_version")) is not int
            ):
                raise ValueError("pressure contrast requires policy evidence version 1")
            policy_mode = {
                "memory": {"fixed": "memory", "candidate": "keep-pages"},
                "shutdown": {"fixed": "shutdown", "candidate": "poll-quiescence"},
            }[mode][arm]
            inspect = (
                native_policy["inspect_policy"]
                if isinstance(native_policy, dict)
                else native_policy.inspect_policy
            )
            effective, limits, exercised = inspect(
                mode, trace, capture, policy_controls, policy_mode
            )
            summary = dict(
                summary,
                policy_contrast=dict(
                    version=1,
                    arm=arm,
                    effective=effective,
                    limits=limits,
                    exercised=exercised,
                ),
            )
        if type(include_populations) is not bool:
            raise ValueError("invalid population request")
        if include_populations:
            populations = {}
            for offer, event in zip(trace["offers"], capture["events"], strict=True):
                if mode == "shutdown":
                    category = (
                        "unsubmitted"
                        if event["status"] == "unsubmitted"
                        else event["seal_phase"] + "/" + event["status"]
                    )
                else:
                    category = offer["kind"] + "/" + event["status"]
                populations[category] = populations.get(category, 0) + 1
            summary = dict(summary, populations=populations)
        return summary
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
    ) as error:
        raise ValueError("malformed successor pressure capture") from error
