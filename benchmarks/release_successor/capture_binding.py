"""Bind one capture scope to previously authenticated offline records.

This is a pure cross-check, not an authority, reservation, or custody validator.
"""

import copy
import re

import request


def bind(*, reservation_bytes, reservation_sha256, phase_manifest_sha256,
         build_receipt_sha256, candidate_revision, candidate_tree, phase,
         evidence, trusted_capture_scope, trusted_boot_id):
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
        if not isinstance(identity, str) or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", identity) is None:
            raise ValueError("invalid candidate identity")
    reservation = request.fields(request.parse(reservation_bytes),
        "format id candidate_revision candidate_tree manifest_sha256 host_id cgroup_id cpus memory_max_bytes memory_swap_max_bytes scratch_max_bytes network not_before_ns expires_ns conditions_sha256")
    if (reservation["format"] != "release-reservation-v3" or
        reservation["candidate_revision"] != candidate_revision or
        reservation["candidate_tree"] != candidate_tree or
        reservation["manifest_sha256"] != phase_manifest_sha256):
        raise ValueError("reservation identity mismatch")
    evidence = copy.deepcopy(evidence)
    scope = copy.deepcopy(trusted_capture_scope)
    if not isinstance(evidence, dict) or evidence.get("format") != "release-evidence-v3":
        raise ValueError("invalid evidence")
    artifact = evidence.get("artifact_scope")
    if (evidence.get("phase") != phase or evidence.get("manifest_sha256") != phase_manifest_sha256 or
        evidence.get("build_receipt_sha256") != build_receipt_sha256 or
        not isinstance(artifact, dict) or artifact.get("revision") != candidate_revision or
        artifact.get("tree") != candidate_tree):
        raise ValueError("evidence identity mismatch")
    names = {"host_id", "boot_id", "cgroup_id", "cpus", "memory_max_bytes",
             "memory_swap_max_bytes", "scratch_max_bytes", "network"}
    if not isinstance(scope, dict) or set(scope) != names:
        raise ValueError("invalid trusted scope")
    for name in ("host_id", "boot_id", "cgroup_id"):
        request.id_(scope[name])
    request.id_(trusted_boot_id)
    cpus = scope["cpus"]
    if (not isinstance(cpus, list) or not cpus or
        any(type(cpu) is not int or cpu < 0 for cpu in cpus) or cpus != sorted(set(cpus))):
        raise ValueError("invalid CPU scope")
    for name in ("memory_max_bytes", "memory_swap_max_bytes", "scratch_max_bytes"):
        request.natural(scope[name])
    if scope["boot_id"] != trusted_boot_id:
        raise ValueError("boot identity mismatch")
    if any(request.canonical(scope[name]) != request.canonical(reservation[name])
           for name in names - {"boot_id"}):
        raise ValueError("reservation scope mismatch")
    family = evidence.get("family")
    request.id_(family)
    network = "private-netns-ipv4-loopback" if family == "ordinary-tcp" else "none"
    if (scope["network"] != network or
        request.canonical(evidence.get("capture_scope")) != request.canonical(scope)):
        raise ValueError("capture scope mismatch")
    return scope
