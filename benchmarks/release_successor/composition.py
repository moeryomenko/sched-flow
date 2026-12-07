"""Synthetic offline validation and claim composition; never real authority."""

import copy

import authority
import claims
import request


def _check(*, trust_bytes, expected_trust_sha256, owner_bytes, custodian_bytes,
           expected_phase, now_ns, request_bytes, manifest_bytes, reservation_bytes,
           conditions_bytes, cohort_bytes, index_bytes, plans, effective_blocks,
           expected_conditions_sha256):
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
                                 owner_bytes, custodian_bytes, expected_mode="synthetic",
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
    _check(**inputs)


def claim_synthetic(db, **inputs):
    """Validate the immutable byte snapshot, then claim the synthetic database."""
    record, primary = _check(**inputs)
    claims.claim(db, request.sha(inputs["request_bytes"]), record["phase"],
                 record["attempts"], primary, expected_store_id=record["store_id"])
