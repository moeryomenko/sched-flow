"""Offline metadata validation and synthetic-only claim composition."""

import copy

import authority
import claims
import request
import scoring


def _check(*, trust_bytes, expected_trust_sha256, owner_bytes, custodian_bytes,
           expected_phase, now_ns, request_bytes, manifest_bytes, reservation_bytes,
           conditions_bytes, cohort_bytes, index_bytes, plans, effective_blocks,
           expected_conditions_sha256, expected_mode):
    # Snapshot all mutable caller inputs before either validator runs.
    raw = (trust_bytes, owner_bytes, custodian_bytes, request_bytes, manifest_bytes,
           reservation_bytes, conditions_bytes, cohort_bytes, index_bytes)
    if any(type(value) is not bytes for value in raw):
        raise ValueError("records must be immutable bytes")
    plans = dict(plans)
    if any(type(value) is not bytes for value in plans.values()):
        raise ValueError("plans must be immutable bytes")
    effective_blocks = copy.deepcopy(effective_blocks)
    authority.validate_authority(trust_bytes, expected_trust_sha256, request_bytes,
                                 owner_bytes, custodian_bytes, expected_mode=expected_mode,
                                 expected_phase=expected_phase, now_ns=now_ns)
    trust = request.parse(trust_bytes)
    pins = {"request": request.sha(request_bytes),
            "manifest": trust["phase_manifest_sha256"],
            "reservation": trust["reservation_sha256"],
            "conditions": expected_conditions_sha256,
            "build_receipt": trust["build_receipt_sha256"],
            "store_id": trust["store_id"], "phase": expected_phase,
            "revision": trust["candidate_revision"], "tree": trust["candidate_tree"]}
    request.validate(request_bytes=request_bytes, manifest_bytes=manifest_bytes,
                     reservation_bytes=reservation_bytes, conditions_bytes=conditions_bytes,
                     cohort_bytes=cohort_bytes, index_bytes=index_bytes, plans=plans,
                     effective_blocks=effective_blocks, pins=pins, now_ns=now_ns)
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


def validate_real_metadata(*, v2_manifest_bytes, expected_real_owner_key_id,
                           expected_real_custodian_key_id, scorer, expected_cells,
                           verified_build, **inputs):
    """Check real-designated metadata only; never claim, dispatch, or report readiness.

    Key identities, trust hash and conditions hash must be independently
    authenticated. The two real key identities must be provisioned outside the
    bundle and must exclude test keys. Full R01 plan verification is a caller
    prerequisite. Block digests are independent published pre-capture
    commitments; this function does not audit captured effective work.
    """
    if type(v2_manifest_bytes) is not bytes:
        raise ValueError("v2 manifest must be immutable bytes")
    inputs = dict(inputs)
    inputs["plans"] = dict(inputs["plans"])
    expected_cells = tuple(tuple(cell) for cell in expected_cells)
    verified_build = copy.deepcopy(verified_build)
    trust = request.parse(inputs["trust_bytes"])
    for key in (expected_real_owner_key_id, expected_real_custodian_key_id):
        request.digest(key)
    if (expected_real_owner_key_id == expected_real_custodian_key_id
            or trust.get("owner_key_id") != expected_real_owner_key_id
            or trust.get("custodian_key_id") != expected_real_custodian_key_id):
        raise ValueError("independently designated real key mismatch")
    if request.sha(v2_manifest_bytes) != trust.get("v2_manifest_sha256"):
        raise ValueError("v2 manifest pin mismatch")
    manifest = request.parse(inputs["manifest_bytes"])
    if manifest.get("v2_manifest_sha256") != trust["v2_manifest_sha256"]:
        raise ValueError("phase manifest v2 pin mismatch")
    _check(**inputs, expected_mode="real")
    v2 = request.parse(v2_manifest_bytes)
    reasons = scoring.validate_phase_manifest(manifest, v2, trust["v2_manifest_sha256"],
                                              inputs["expected_phase"], expected_cells)
    if reasons:
        raise ValueError(f"invalid phase manifest: {reasons}")
    expected_build = {"revision": trust["candidate_revision"],
                      "tree": trust["candidate_tree"],
                      "manifest_sha256": trust["v2_manifest_sha256"]}
    if verified_build != expected_build:
        raise ValueError("independently verified build identity mismatch")
    for cell, identity in zip(manifest["cells"], expected_cells):
        scoring.validate_score_plan(scorer, inputs["plans"][identity],
                                    cell["score_plan_sha256"], cell,
                                    inputs["expected_phase"], identity, verified_build)


def claim_synthetic(db, **inputs):
    """Validate the immutable byte snapshot, then claim the synthetic database."""
    record, primary = _check(**inputs, expected_mode="synthetic")
    claims.claim(db, request.sha(inputs["request_bytes"]), record["phase"],
                 record["attempts"], primary, expected_store_id=record["store_id"])
