"""Offline metadata validation and synthetic-only claim composition."""

import copy

import authority
import build_receipt
import claims
import request
import scoring


def _check(
    *,
    trust_bytes,
    expected_trust_sha256,
    owner_bytes,
    custodian_bytes,
    expected_phase,
    now_ns,
    request_bytes,
    manifest_bytes,
    reservation_bytes,
    conditions_bytes,
    cohort_bytes,
    index_bytes,
    plans,
    effective_blocks,
    expected_conditions_sha256,
    expected_lab_conditions_sha256,
    lab_conditions_bytes,
    expected_mode,
):
    # Snapshot all mutable caller inputs before either validator runs.
    raw = (
        trust_bytes,
        owner_bytes,
        custodian_bytes,
        request_bytes,
        manifest_bytes,
        reservation_bytes,
        conditions_bytes,
        lab_conditions_bytes,
        cohort_bytes,
        index_bytes,
    )
    if any(type(value) is not bytes for value in raw):
        raise ValueError("records must be immutable bytes")
    plans = dict(plans)
    if any(type(value) is not bytes for value in plans.values()):
        raise ValueError("plans must be immutable bytes")
    effective_blocks = copy.deepcopy(effective_blocks)
    authority.validate_authority(
        trust_bytes,
        expected_trust_sha256,
        request_bytes,
        owner_bytes,
        custodian_bytes,
        expected_mode=expected_mode,
        expected_phase=expected_phase,
        now_ns=now_ns,
    )
    trust = request.parse(trust_bytes)
    pins = {
        "request": request.sha(request_bytes),
        "manifest": trust["phase_manifest_sha256"],
        "reservation": trust["reservation_sha256"],
        "conditions": expected_conditions_sha256,
        "lab_conditions": expected_lab_conditions_sha256,
        "build_receipt": trust["build_receipt_sha256"],
        "store_id": trust["store_id"],
        "phase": expected_phase,
        "revision": trust["candidate_revision"],
        "tree": trust["candidate_tree"],
    }
    request.validate(
        request_bytes=request_bytes,
        manifest_bytes=manifest_bytes,
        reservation_bytes=reservation_bytes,
        conditions_bytes=conditions_bytes,
        cohort_bytes=cohort_bytes,
        index_bytes=index_bytes,
        plans=plans,
        effective_blocks=effective_blocks,
        pins=pins,
        now_ns=now_ns,
        lab_conditions_bytes=lab_conditions_bytes,
    )
    manifest = request.parse(manifest_bytes)
    primary, ordinal = set(), 0
    for cell in manifest["cells"]:
        plan = request.parse(plans[(cell["family"], cell["case"], cell["load"])])
        primary.update(range(ordinal, ordinal + len(plan["primary"])))
        ordinal += len(plan["primary"]) + len(plan["reserve"])
    return request.parse(request_bytes), primary


def validate_synthetic(**inputs):
    """Check synthetic offline bindings only; return no authority or claim."""
    _check(**inputs, expected_mode="synthetic")


def validate_real_metadata(
    *,
    v2_manifest_bytes,
    expected_real_owner_key_id,
    expected_real_custodian_key_id,
    scorer,
    expected_cells,
    receipt_bytes,
    spec_bytes,
    artifact_scope,
    arm_binary_roles,
    trusted_preflight,
    trusted_checkout,
    **inputs,
):
    """Check real-designated metadata only; never claim, dispatch, or report readiness.

    Key identities, trust hash and conditions hash must be independently
    authenticated. The two real key identities must be provisioned outside the
    bundle and must exclude test keys. The per-cell role mapping,
    verifier and checkout are independently trusted. Qualification and
    effective-work audit remain separate requirements. The receipt is checked
    only after signed inputs authenticate; block digests are independent
    published pre-capture commitments.
    """
    if type(v2_manifest_bytes) is not bytes:
        raise ValueError("v2 manifest must be immutable bytes")
    inputs = dict(inputs)
    inputs["plans"] = dict(inputs["plans"])
    expected_cells = tuple(tuple(cell) for cell in expected_cells)
    artifact_scope = copy.deepcopy(artifact_scope)
    arm_binary_roles = copy.deepcopy(arm_binary_roles)
    trust = request.parse(inputs["trust_bytes"])
    for key in (expected_real_owner_key_id, expected_real_custodian_key_id):
        request.digest(key)
    if (
        expected_real_owner_key_id == expected_real_custodian_key_id
        or trust.get("owner_key_id") != expected_real_owner_key_id
        or trust.get("custodian_key_id") != expected_real_custodian_key_id
    ):
        raise ValueError("independently designated real key mismatch")
    if request.sha(v2_manifest_bytes) != trust.get("v2_manifest_sha256"):
        raise ValueError("v2 manifest pin mismatch")
    manifest = request.parse(inputs["manifest_bytes"])
    if manifest.get("v2_manifest_sha256") != trust["v2_manifest_sha256"]:
        raise ValueError("phase manifest v2 pin mismatch")
    _check(**inputs, expected_mode="real")
    v2 = request.parse(v2_manifest_bytes)
    reasons = scoring.validate_phase_manifest(
        manifest,
        v2,
        trust["v2_manifest_sha256"],
        inputs["expected_phase"],
        expected_cells,
    )
    if reasons:
        raise ValueError(f"invalid phase manifest: {reasons}")
    receipt = build_receipt.validate_build_receipt(
        receipt_bytes,
        trust["build_receipt_sha256"],
        v2_manifest_bytes,
        trust["v2_manifest_sha256"],
        spec_bytes,
        manifest["spec_sha256"],
        manifest,
        artifact_scope,
        trusted_preflight=trusted_preflight,
        trusted_checkout=trusted_checkout,
    )
    verified_build = {
        key: receipt[key] for key in ("revision", "tree", "manifest_sha256")
    }
    if (
        not isinstance(arm_binary_roles, dict)
        or set(arm_binary_roles) != set(expected_cells)
        or any(
            not isinstance(roles, dict)
            or set(roles) != {"fixed", "candidate"}
            or any(
                not isinstance(role, str) or role not in artifact_scope["binaries"]
                for role in roles.values()
            )
            for roles in arm_binary_roles.values()
        )
    ):
        raise ValueError("invalid independent arm binary roles")
    for cell, identity in zip(manifest["cells"], expected_cells):
        plan = scoring.validate_score_plan(
            scorer,
            inputs["plans"][identity],
            cell["score_plan_sha256"],
            cell,
            inputs["expected_phase"],
            identity,
            verified_build,
        )
        for slot in plan["primary"] + plan["reserve"]:
            for arm, role in arm_binary_roles[identity].items():
                if (
                    slot["arm_descriptor"]["arms"][arm]["binary_sha256"]
                    != artifact_scope["binaries"][role]
                ):
                    raise ValueError("arm binary role mismatch")


def claim_synthetic(db, **inputs):
    """Validate the immutable byte snapshot, then claim the synthetic database."""
    record, primary = _check(**inputs, expected_mode="synthetic")
    claims.claim(
        db,
        request.sha(inputs["request_bytes"]),
        record["phase"],
        record["attempts"],
        primary,
        expected_store_id=record["store_id"],
    )
