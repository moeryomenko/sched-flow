"""Offline v3 scoring checks. No workloads or sealed inputs are executed.

This module currently implements the phase-manifest validation slice only.
An empty result does not qualify evidence or constitute a score.
"""

import json
import re

FAMILIES = ("scan", "chase", "mixed-ts-ves", "saturated-smt", "file",
            "ordinary-tcp", "cancel", "memory", "shutdown")
_MANIFEST_KEYS = {"format", "v2_manifest_sha256", "candidate_revision",
                  "candidate_tree", "methodology_sha256", "spec_sha256",
                  "quality", "cells"}
_CELL_KEYS = {"family", "case", "load", "geometry", "controls", "classes",
              "objective", "score_plan_sha256", "evidence_schema"}


def _digest(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def _same(a, b):
    try:
        return json.dumps(a, sort_keys=True, allow_nan=False) == json.dumps(
            b, sort_keys=True, allow_nan=False)
    except (TypeError, ValueError):
        return False


def validate_phase_manifest(manifest, v2_manifest, v2_sha256, phase, expected_cells):
    """Return validation reasons; an empty list is not a score or qualification.

    expected_cells must be the independently derived ordered v2 matrix, including
    all nine families. Callers must establish its provenance and verify all bytes.
    No caller-supplied matrix can establish missing release geometry.
    """
    reasons = []
    if phase not in ("calibration", "held-out"):
        return ["unsupported phase"]
    if not isinstance(manifest, dict) or set(manifest) != _MANIFEST_KEYS:
        return ["invalid phase manifest fields"]
    expected_format = ("release-calibration-manifest-v3" if phase == "calibration"
                       else "release-manifest-v3")
    if manifest["format"] != expected_format:
        reasons.append("incorrect phase manifest format")
    if not _digest(v2_sha256) or manifest["v2_manifest_sha256"] != v2_sha256:
        reasons.append("v2 manifest digest mismatch")
    if not isinstance(v2_manifest, dict) or not _same(manifest["quality"], v2_manifest.get("quality")):
        reasons.append("v2 quality thresholds differ")
    for key in ("methodology_sha256", "spec_sha256"):
        if not _digest(manifest[key]) or not isinstance(v2_manifest, dict) or manifest[key] != v2_manifest.get(key):
            reasons.append(f"{key} differs from v2")
    for key in ("candidate_revision", "candidate_tree"):
        if not isinstance(manifest[key], str) or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", manifest[key]) is None:
            reasons.append(f"invalid {key}")
    try:
        expected = [tuple(item) for item in expected_cells]
        if any(len(item) != 3 or any(not isinstance(x, str) or not x for x in item) for item in expected):
            raise ValueError
        if len(set(expected)) != len(expected) or {item[0] for item in expected} != set(FAMILIES):
            raise ValueError
    except (TypeError, ValueError):
        return reasons + ["incomplete or invalid independently derived matrix"]
    cells = manifest["cells"]
    if not isinstance(cells, list):
        return reasons + ["cells must be an array"]
    actual = []
    keys = _CELL_KEYS | ({"qualification_sha256"} if phase == "held-out" else set())
    for index, cell in enumerate(cells):
        if not isinstance(cell, dict) or set(cell) != keys:
            reasons.append(f"cell {index}: invalid fields")
            continue
        actual.append((cell["family"], cell["case"], cell["load"]))
        for name in ("geometry", "controls", "objective"):
            if not isinstance(cell[name], dict) or not cell[name]:
                reasons.append(f"cell {index}: missing {name}")
        classes = cell["classes"]
        if (not isinstance(classes, list) or not classes or
            any(not isinstance(c, str) or not c for c in classes) or
            len(set(classes)) != len(classes)):
            reasons.append(f"cell {index}: invalid classes")
        if cell["evidence_schema"] != "release-evidence-v3":
            reasons.append(f"cell {index}: incorrect evidence schema")
        for name in ("score_plan_sha256",) + (("qualification_sha256",) if phase == "held-out" else ()):
            if not _digest(cell[name]):
                reasons.append(f"cell {index}: invalid {name}")
    if actual != expected:
        reasons.append("cell order or coverage differs from the v2 matrix")
    return reasons

_QUALIFICATION_KEYS = {"format", "family", "case", "load", "geometry", "controls",
                       "classes", "objective", "required_metrics", "observation_rules",
                       "independence_rules", "calibration_evidence_sha256",
                       "calibration_manifest_sha256"}
_INDEPENDENCE = {"fresh_process": True, "nonoverlap": True,
                 "distinct_effective_work": True, "same_host_boot": True}


def validate_qualification(qualification, cell):
    """Check qualification structure and cell bindings, not its authority or truth."""
    if not isinstance(qualification, dict) or set(qualification) != _QUALIFICATION_KEYS:
        return ["invalid qualification fields"]
    reasons = []
    if qualification["format"] != "release-qualification-v3":
        reasons.append("incorrect qualification format")
    if not isinstance(cell, dict):
        return reasons + ["invalid manifest cell"]
    for key in ("family", "case", "load", "geometry", "controls", "classes", "objective"):
        if key not in cell or not _same(qualification[key], cell[key]):
            reasons.append(f"qualification {key} mismatch")
    for key in ("calibration_evidence_sha256", "calibration_manifest_sha256"):
        if not _digest(qualification[key]):
            reasons.append(f"invalid {key}")
    if not _same(qualification["independence_rules"], _INDEPENDENCE):
        reasons.append("invalid independence rules")
    metrics, rules = qualification["required_metrics"], qualification["observation_rules"]
    if (not isinstance(metrics, list) or not metrics or
        any(not isinstance(metric, str) or not metric for metric in metrics) or
        metrics != sorted(set(metrics))):
        return reasons + ["invalid required metrics"]
    if not isinstance(rules, dict) or set(rules) != set(metrics):
        return reasons + ["observation rules do not match metrics"]
    for metric, rule in rules.items():
        if (not isinstance(rule, dict) or set(rule) != {"scope", "source", "minimum_count"}
            or rule["scope"] not in ("class", "run")
            or not isinstance(rule["source"], str) or not rule["source"]
            or type(rule["minimum_count"]) is not int or rule["minimum_count"] < 0):
            reasons.append(f"invalid observation rule for {metric}")
    return reasons
