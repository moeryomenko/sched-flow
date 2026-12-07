"""Bind one capture scope to previously authenticated offline records.

This is a pure cross-check, not an authority, reservation, or custody validator.
"""

import copy
import re

import request


def bind(
    *,
    reservation_bytes,
    reservation_sha256,
    phase_manifest_sha256,
    build_receipt_sha256,
    candidate_revision,
    candidate_tree,
    phase,
    evidence,
    trusted_capture_scope,
    trusted_boot_id,
    conditions_bytes,
    manifest_bytes,
    request_bytes,
    request_sha256,
    expected_cell,
    trusted_observations,
    lab_conditions_bytes,
    expected_lab_conditions_sha256,
    trusted_namespaces
):
    """Return a snapshot of the trusted scope after all bindings match.

    The caller must previously validate the exact reservation and independently
    authenticate all pins, candidate identity and phase via both decisions.
    The build receipt and phase manifest must have been validated against that
    identity. The capture scope and boot identity come from independent trusted
    custody observations, never from the descriptor. This function checks no
    clocks, isolation, execution, custody records or operational permission.
    """
    if type(reservation_bytes) is not bytes:
        raise ValueError("reservation must be immutable bytes")
    for pin in (reservation_sha256, phase_manifest_sha256, build_receipt_sha256):
        request.digest(pin)
    if request.sha(reservation_bytes) != reservation_sha256:
        raise ValueError("reservation pin mismatch")
    if phase not in ("calibration", "held-out"):
        raise ValueError("invalid phase")
    for identity in (candidate_revision, candidate_tree):
        if (
            not isinstance(identity, str)
            or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", identity) is None
        ):
            raise ValueError("invalid candidate identity")
    reservation = request.fields(
        request.parse(reservation_bytes),
        "format id candidate_revision candidate_tree manifest_sha256 host_id cgroup_id cpus memory_max_bytes memory_swap_max_bytes scratch_max_bytes network not_before_ns expires_ns conditions_sha256",
    )
    if (
        reservation["format"] != "release-reservation-v3"
        or reservation["candidate_revision"] != candidate_revision
        or reservation["candidate_tree"] != candidate_tree
        or reservation["manifest_sha256"] != phase_manifest_sha256
    ):
        raise ValueError("reservation identity mismatch")
    request.digest(request_sha256)
    if (
        type(conditions_bytes) is not bytes
        or request.sha(conditions_bytes) != reservation["conditions_sha256"]
        or type(manifest_bytes) is not bytes
        or request.sha(manifest_bytes) != phase_manifest_sha256
    ):
        raise ValueError("conditions or manifest pin mismatch")
    if type(request_bytes) is not bytes or request.sha(request_bytes) != request_sha256:
        raise ValueError("request pin mismatch")
    signed_request = request.parse(request_bytes)
    if (
        signed_request.get("phase") != phase
        or signed_request.get("reservation_sha256") != reservation_sha256
        or signed_request.get("manifest_sha256") != phase_manifest_sha256
    ):
        raise ValueError("request identity mismatch")
    if (
        type(lab_conditions_bytes) is not bytes
        or request.sha(lab_conditions_bytes)
        != request.digest(expected_lab_conditions_sha256)
        or request.parse(conditions_bytes).get("lab_conditions_sha256")
        != expected_lab_conditions_sha256
    ):
        raise ValueError("lab conditions mismatch")
    manifest = request.parse(manifest_bytes)
    modes = request.validate_network_conditions(
        conditions_bytes, manifest.get("cells"), reservation["network"]
    )
    if not isinstance(expected_cell, tuple) or expected_cell not in modes:
        raise ValueError("cell not in conditions")
    evidence = copy.deepcopy(evidence)
    scope = copy.deepcopy(trusted_capture_scope)
    if (
        not isinstance(evidence, dict)
        or evidence.get("format") != "release-evidence-v3"
    ):
        raise ValueError("invalid evidence")
    artifact = evidence.get("artifact_scope")
    if (
        evidence.get("phase") != phase
        or evidence.get("manifest_sha256") != phase_manifest_sha256
        or evidence.get("build_receipt_sha256") != build_receipt_sha256
        or not isinstance(artifact, dict)
        or artifact.get("revision") != candidate_revision
        or artifact.get("tree") != candidate_tree
    ):
        raise ValueError("evidence identity mismatch")
    names = {
        "host_id",
        "boot_id",
        "cgroup_id",
        "cpus",
        "memory_max_bytes",
        "memory_swap_max_bytes",
        "scratch_max_bytes",
        "network",
    }
    if not isinstance(scope, dict) or set(scope) != names:
        raise ValueError("invalid trusted scope")
    for name in ("host_id", "boot_id", "cgroup_id"):
        request.id_(scope[name])
    request.id_(trusted_boot_id)
    cpus = scope["cpus"]
    if (
        not isinstance(cpus, list)
        or not cpus
        or any(type(cpu) is not int or cpu < 0 for cpu in cpus)
        or cpus != sorted(set(cpus))
    ):
        raise ValueError("invalid CPU scope")
    for name in ("memory_max_bytes", "memory_swap_max_bytes", "scratch_max_bytes"):
        request.natural(scope[name])
    if scope["boot_id"] != trusted_boot_id:
        raise ValueError("boot identity mismatch")
    if any(
        request.canonical(scope[name]) != request.canonical(reservation[name])
        for name in names - {"boot_id", "network"}
    ):
        raise ValueError("reservation scope mismatch")
    if tuple(evidence.get(k) for k in ("family", "case", "load")) != expected_cell:
        raise ValueError("capture cell mismatch")
    network = modes[expected_cell]
    attempts = evidence.get("attempts")
    if not isinstance(attempts, list) or not attempts:
        raise ValueError("missing attempts")
    signed_attempts = signed_request.get("attempts")
    if not isinstance(signed_attempts, list):
        raise ValueError("invalid signed attempts")
    signed_slots = [
        item.get("slot_id")
        for item in signed_attempts
        if isinstance(item, dict)
        and tuple(item.get(k) for k in ("family", "case", "load")) == expected_cell
    ]
    if (
        not signed_slots
        or len(signed_slots) != len(set(signed_slots))
        or [item.get("slot_id") for item in attempts if isinstance(item, dict)]
        != signed_slots
    ):
        raise ValueError("signed attempt coverage mismatch")
    expected = {}
    for attempt in attempts:
        if not isinstance(attempt, dict):
            raise ValueError("invalid attempt")
        slot = request.id_(attempt.get("slot_id"))
        for arm in ("fixed", "candidate"):
            pin = attempt.get(arm + "_sha256")
            if pin is not None:
                request.digest(pin)
                if (slot, arm) in expected:
                    raise ValueError("duplicate arm")
                expected[(slot, arm)] = pin
    if (
        not expected
        or not isinstance(trusted_observations, dict)
        or set(trusted_observations) != set(expected)
        or not isinstance(trusted_namespaces, dict)
        or set(trusted_namespaces) != set(expected)
    ):
        raise ValueError("observation coverage mismatch")
    for (slot, arm), pin in expected.items():
        observation = trusted_observations[(slot, arm)]
        request.fields(
            observation,
            "phase request_sha256 reservation_sha256 family case load slot_id arm capture_sha256 candidate_revision candidate_tree network namespace_id isolation_verified unexpected_access loopback_only",
        )
        identity = (
            observation["phase"],
            observation["request_sha256"],
            observation["reservation_sha256"],
            observation["family"],
            observation["case"],
            observation["load"],
            observation["slot_id"],
            observation["arm"],
            observation["capture_sha256"],
            observation["candidate_revision"],
            observation["candidate_tree"],
            observation["network"],
        )
        if identity != (
            phase,
            request_sha256,
            reservation_sha256,
            *expected_cell,
            slot,
            arm,
            pin,
            candidate_revision,
            candidate_tree,
            network,
        ):
            raise ValueError("observation identity mismatch")
        if (
            observation["isolation_verified"] is not True
            or observation["unexpected_access"] is not False
        ):
            raise ValueError("network isolation unproven")
        if network == "private-netns-ipv4-loopback":
            request.id_(trusted_namespaces[(slot, arm)])
            if (
                observation["namespace_id"] != trusted_namespaces[(slot, arm)]
                or observation["loopback_only"] is not True
            ):
                raise ValueError("namespace or loopback boundary unproven")
        elif (
            observation["namespace_id"] is not None
            or trusted_namespaces[(slot, arm)] is not None
            or observation["loopback_only"] is not False
        ):
            raise ValueError("unexpected namespace or loopback claim")
    if scope["network"] != network or request.canonical(
        evidence.get("capture_scope")
    ) != request.canonical(scope):
        raise ValueError("capture scope mismatch")
    return scope
