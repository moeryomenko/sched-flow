"""Bind qualification records to authenticated requests and calibration bytes.

This validates links, not calibration measurements, metric completeness, or
release eligibility. All pins, matrix coverage and descriptor digests supplied
by the caller must be independently authenticated and resolved.
"""

import authority
import scoring


def validate(
    *,
    trust_bytes,
    expected_trust_sha256,
    expected_mode,
    now_ns,
    request_bytes,
    owner_bytes,
    custodian_bytes,
    qualification_bytes,
    heldout_manifest_bytes,
    calibration_manifest_bytes,
    calibration_report_bytes,
    calibration_index_bytes,
    calibration_descriptor_sha256s,
    calibration_descriptors,
    verified_artifact_scope,
    v2_manifest_bytes,
    expected_cells,
    cell_identity,
    scorer=None,
    plan_bytes=None,
    independent_build=None,
):
    """Raise ValueError on an invalid binding; return no qualification verdict.

    Inputs are immutable snapshots. The trust pin, v2 bytes, expected ordered
    cells, cell identity and ordered calibration descriptor hashes must be
    independently supplied. The caller must resolve and audit the descriptors,
    captures and reports; index path syntax alone does not resolve files.
    The caller must independently resolve and audit the exact receipt and
    its contents, as well as the descriptor paths and underlying captures.
    verified_artifact_scope must come from that independently verified receipt.
    For v4, the caller independently authenticates the native scorer and the
    build manifest identity (including its digest), and supplies immutable plan
    bytes. This is a design binding, not an audit or qualification verdict.
    """
    records = (
        trust_bytes,
        request_bytes,
        owner_bytes,
        custodian_bytes,
        qualification_bytes,
        heldout_manifest_bytes,
        calibration_manifest_bytes,
        calibration_report_bytes,
        calibration_index_bytes,
        v2_manifest_bytes,
    )
    if any(type(raw) is not bytes for raw in records):
        raise ValueError("records must be immutable bytes")
    authority.validate_authority(
        trust_bytes,
        expected_trust_sha256,
        request_bytes,
        owner_bytes,
        custodian_bytes,
        expected_mode=expected_mode,
        expected_phase="qualification",
        now_ns=now_ns,
    )
    trust, req, qual, held, calibration, report, index, v2 = map(
        authority._parse,
        (
            trust_bytes,
            request_bytes,
            qualification_bytes,
            heldout_manifest_bytes,
            calibration_manifest_bytes,
            calibration_report_bytes,
            calibration_index_bytes,
            v2_manifest_bytes,
        ),
    )

    def require(condition, message):
        if not condition:
            raise ValueError(message)

    require(trust["phase"] == "held-out", "trust must bind held-out phase")
    require(
        authority._sha(heldout_manifest_bytes) == trust["phase_manifest_sha256"],
        "held-out manifest pin mismatch",
    )
    require(
        authority._sha(v2_manifest_bytes) == trust["v2_manifest_sha256"],
        "v2 manifest pin mismatch",
    )
    v2_hash = authority._sha(v2_manifest_bytes)
    for phase, manifest in (("held-out", held), ("calibration", calibration)):
        reasons = scoring.validate_phase_manifest(
            manifest, v2, v2_hash, phase, expected_cells
        )
        require(not reasons, f"invalid {phase} manifest: {reasons}")
        require(
            all(
                manifest[k] == trust[k]
                for k in ("candidate_revision", "candidate_tree")
            ),
            f"{phase} candidate mismatch",
        )
    require(
        isinstance(cell_identity, tuple)
        and len(cell_identity) == 3
        and all(isinstance(x, str) and x for x in cell_identity),
        "invalid cell identity",
    )

    def find_cell(manifest):
        cells = [
            cell
            for cell in manifest["cells"]
            if tuple(cell[k] for k in ("family", "case", "load")) == cell_identity
        ]
        require(len(cells) == 1, "missing or duplicate cell")
        return cells[0]

    cell = find_cell(held)
    find_cell(calibration)
    qhash = authority._sha(qualification_bytes)
    require(
        req["qualification_sha256"] == qhash == cell["qualification_sha256"],
        "qualification digest mismatch",
    )
    plan = None
    if qual.get("format") == "release-qualification-v4":
        require(
            isinstance(independent_build, dict)
            and isinstance(verified_artifact_scope, dict)
            and independent_build.get("revision") == trust["candidate_revision"]
            and independent_build.get("tree") == trust["candidate_tree"]
            and independent_build.get("revision")
            == verified_artifact_scope.get("revision")
            and independent_build.get("tree") == verified_artifact_scope.get("tree"),
            "independent build identity mismatch",
        )
        plan = scoring.validate_score_plan(
            scorer,
            plan_bytes,
            cell["score_plan_sha256"],
            cell,
            "held-out",
            cell_identity,
            independent_build,
        )
    reasons = scoring.validate_qualification(qual, cell, scorer=scorer, plan=plan)
    require(not reasons, f"invalid qualification: {reasons}")
    cal_hash = authority._sha(calibration_manifest_bytes)
    require(
        qual["calibration_manifest_sha256"] == cal_hash, "calibration manifest mismatch"
    )
    require(
        qual["calibration_evidence_sha256"] == authority._sha(calibration_report_bytes),
        "calibration report mismatch",
    )
    require(
        isinstance(report, dict)
        and set(report)
        == {"format", "manifest_sha256", "evidence_index_sha256", "cells", "status"}
        and report["format"] == "release-score-v3"
        and report["manifest_sha256"] == cal_hash
        and report["evidence_index_sha256"] == authority._sha(calibration_index_bytes)
        and report["status"] in ("pass", "fail", "inconclusive")
        and isinstance(report["cells"], list),
        "invalid calibration report binding",
    )
    identities = []
    for item in report["cells"]:
        require(
            isinstance(item, dict)
            and set(item)
            == {"family", "case", "load", "status", "report_sha256", "reasons"}
            and item["status"] in ("pass", "fail", "inconclusive")
            and scoring._digest(item["report_sha256"])
            and isinstance(item["reasons"], list)
            and all(isinstance(x, str) for x in item["reasons"]),
            "invalid calibration report cell",
        )
        identities.append(tuple(item[k] for k in ("family", "case", "load")))
    require(
        identities == list(expected_cells) and cell_identity in identities,
        "calibration report coverage mismatch",
    )
    reasons = scoring.validate_evidence_index(
        index, cal_hash, calibration_descriptor_sha256s
    )
    require(
        not reasons and len(calibration_descriptor_sha256s) == len(expected_cells),
        f"invalid calibration index: {reasons}",
    )

    require(
        isinstance(verified_artifact_scope, dict)
        and set(verified_artifact_scope)
        == {"revision", "tree", "binaries", "dependencies"}
        and verified_artifact_scope["revision"] == trust["candidate_revision"]
        and verified_artifact_scope["tree"] == trust["candidate_tree"]
        and all(
            isinstance(verified_artifact_scope[name], dict)
            and bool(verified_artifact_scope[name])
            and all(
                isinstance(role, str) and bool(role) and scoring._digest(pin)
                for role, pin in verified_artifact_scope[name].items()
            )
            for name in ("binaries", "dependencies")
        ),
        "invalid independently verified artifact scope",
    )
    require(
        isinstance(calibration_descriptors, (list, tuple))
        and len(calibration_descriptors) == len(expected_cells),
        "calibration descriptor coverage mismatch",
    )
    fields = {
        "format",
        "family",
        "case",
        "load",
        "phase",
        "score_plan_sha256",
        "receipts_sha256",
        "qualification_sha256",
        "build_receipt_sha256",
        "manifest_sha256",
        "artifact_scope",
        "capture_scope",
        "attempts",
    }
    for raw, pin, identity, cal_cell in zip(
        calibration_descriptors,
        calibration_descriptor_sha256s,
        expected_cells,
        calibration["cells"],
        strict=True,
    ):
        require(
            type(raw) is bytes and authority._sha(raw) == pin,
            "calibration descriptor digest mismatch",
        )
        descriptor = authority._parse(raw)
        require(
            isinstance(descriptor, dict) and set(descriptor) == fields,
            "invalid calibration descriptor fields",
        )
        artifact = descriptor["artifact_scope"]
        require(
            descriptor["format"] == "release-evidence-v3"
            and tuple(descriptor[k] for k in ("family", "case", "load")) == identity
            and descriptor["phase"] == "calibration"
            and descriptor["qualification_sha256"] is None
            and descriptor["manifest_sha256"] == cal_hash
            and descriptor["score_plan_sha256"] == cal_cell["score_plan_sha256"]
            and descriptor["build_receipt_sha256"] == trust["build_receipt_sha256"]
            and scoring._same(artifact, verified_artifact_scope),
            "calibration descriptor identity or build mismatch",
        )
