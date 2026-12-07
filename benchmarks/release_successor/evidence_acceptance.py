"""Bind fresh evidence-acceptance decisions to previously authorized inputs."""

import authority
import scoring


def validate(
    *,
    trust_bytes,
    expected_trust_sha256,
    expected_mode,
    expected_phase,
    now_ns,
    original_request_bytes,
    expected_original_request_sha256,
    phase_manifest_bytes,
    acceptance_request_bytes,
    owner_bytes,
    custodian_bytes,
    evidence_index_bytes,
    descriptor_sha256s,
):
    """Validate offline acceptance bindings; return no score or dispatch authority.

    The original request pin must be independently authenticated from the request
    validated at operation time. Its old decisions need not remain current.
    The caller independently resolves each index path, hashes its descriptor,
    and supplies those digests in manifest order. The caller also validates the
    original request, manifest, custody state and evidence separately.
    """
    records = (
        trust_bytes,
        original_request_bytes,
        phase_manifest_bytes,
        acceptance_request_bytes,
        owner_bytes,
        custodian_bytes,
        evidence_index_bytes,
    )
    if any(type(raw) is not bytes for raw in records):
        raise ValueError("records must be immutable bytes")
    if expected_phase not in ("calibration", "held-out"):
        raise ValueError("invalid selected phase")
    authority._hex(expected_original_request_sha256)
    if authority._sha(original_request_bytes) != expected_original_request_sha256:
        raise ValueError("original request pin mismatch")
    authority.validate_authority(
        trust_bytes,
        expected_trust_sha256,
        acceptance_request_bytes,
        owner_bytes,
        custodian_bytes,
        expected_mode=expected_mode,
        expected_phase="evidence-acceptance",
        now_ns=now_ns,
    )
    trust, original, manifest, acceptance, index = map(
        authority._parse,
        (
            trust_bytes,
            original_request_bytes,
            phase_manifest_bytes,
            acceptance_request_bytes,
            evidence_index_bytes,
        ),
    )
    authority._fields(
        original,
        "format phase store_id manifest_sha256 build_receipt_sha256 reservation_sha256 cohort_commitment_sha256 score_plan_sha256 evidence_index_sha256 attempts",
    )
    if (
        trust["phase"] != expected_phase
        or original["phase"] != expected_phase
        or original["format"] != "release-request-v3"
        or original["evidence_index_sha256"] is not None
        or original["store_id"] != trust["store_id"]
        or original["manifest_sha256"] != trust["phase_manifest_sha256"]
        or original["build_receipt_sha256"] != trust["build_receipt_sha256"]
        or original["reservation_sha256"] != trust["reservation_sha256"]
        or authority._sha(phase_manifest_bytes) != trust["phase_manifest_sha256"]
        or not isinstance(manifest, dict)
        or manifest.get("format")
        != (
            "release-calibration-manifest-v3"
            if expected_phase == "calibration"
            else "release-manifest-v3"
        )
        or manifest.get("v2_manifest_sha256") != trust["v2_manifest_sha256"]
        or any(
            manifest.get(k) != trust[k]
            for k in ("candidate_revision", "candidate_tree")
        )
    ):
        raise ValueError("original request, phase or trust binding mismatch")
    if acceptance["request_sha256"] != expected_original_request_sha256 or acceptance[
        "evidence_index_sha256"
    ] != authority._sha(evidence_index_bytes):
        raise ValueError("acceptance request binding mismatch")
    cells = manifest.get("cells")
    if (
        not isinstance(cells, list)
        or not cells
        or not isinstance(descriptor_sha256s, list)
        or len(descriptor_sha256s) != len(cells)
    ):
        raise ValueError("descriptor coverage mismatch")
    reasons = scoring.validate_evidence_index(
        index, trust["phase_manifest_sha256"], descriptor_sha256s
    )
    if reasons:
        raise ValueError(f"invalid evidence index: {reasons}")
