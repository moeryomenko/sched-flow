"""Offline v3 scoring checks. No workloads or sealed inputs are executed.

Structural checks and comparisons do not qualify evidence or constitute
a release decision.
"""

import hashlib
import io
import json
import os
import stat
import tempfile
from pathlib import Path
from contextlib import ExitStack
import re

FAMILIES = (
    "scan",
    "chase",
    "mixed-ts-ves",
    "saturated-smt",
    "file",
    "ordinary-tcp",
    "cancel",
    "memory",
    "shutdown",
)
_MANIFEST_KEYS = {
    "format",
    "v2_manifest_sha256",
    "candidate_revision",
    "candidate_tree",
    "methodology_sha256",
    "spec_sha256",
    "quality",
    "cells",
}
_CELL_KEYS = {
    "family",
    "case",
    "load",
    "geometry",
    "controls",
    "classes",
    "objective",
    "score_plan_sha256",
    "evidence_schema",
}


def _digest(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def _same(a, b):
    try:
        return json.dumps(a, sort_keys=True, allow_nan=False) == json.dumps(
            b, sort_keys=True, allow_nan=False
        )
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
    expected_format = (
        "release-calibration-manifest-v3"
        if phase == "calibration"
        else "release-manifest-v3"
    )
    if manifest["format"] != expected_format:
        reasons.append("incorrect phase manifest format")
    if not _digest(v2_sha256) or manifest["v2_manifest_sha256"] != v2_sha256:
        reasons.append("v2 manifest digest mismatch")
    if not isinstance(v2_manifest, dict) or not _same(
        manifest["quality"], v2_manifest.get("quality")
    ):
        reasons.append("v2 quality thresholds differ")
    for key in ("methodology_sha256", "spec_sha256"):
        if (
            not _digest(manifest[key])
            or not isinstance(v2_manifest, dict)
            or manifest[key] != v2_manifest.get(key)
        ):
            reasons.append(f"{key} differs from v2")
    for key in ("candidate_revision", "candidate_tree"):
        if (
            not isinstance(manifest[key], str)
            or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", manifest[key]) is None
        ):
            reasons.append(f"invalid {key}")
    try:
        expected = [tuple(item) for item in expected_cells]
        if any(
            len(item) != 3 or any(not isinstance(x, str) or not x for x in item)
            for item in expected
        ):
            raise ValueError
        if len(set(expected)) != len(expected) or {item[0] for item in expected} != set(
            FAMILIES
        ):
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
        if (
            not isinstance(classes, list)
            or not classes
            or any(not isinstance(c, str) or not c for c in classes)
            or len(set(classes)) != len(classes)
        ):
            reasons.append(f"cell {index}: invalid classes")
        if cell["evidence_schema"] != "release-evidence-v3":
            reasons.append(f"cell {index}: incorrect evidence schema")
        for name in ("score_plan_sha256",) + (
            ("qualification_sha256",) if phase == "held-out" else ()
        ):
            if not _digest(cell[name]):
                reasons.append(f"cell {index}: invalid {name}")
    if actual != expected:
        reasons.append("cell order or coverage differs from the v2 matrix")
    return reasons


_QUALIFICATION_KEYS = {
    "format",
    "family",
    "case",
    "load",
    "geometry",
    "controls",
    "classes",
    "objective",
    "required_metrics",
    "observation_rules",
    "independence_rules",
    "calibration_evidence_sha256",
    "calibration_manifest_sha256",
}
_INDEPENDENCE = {
    "fresh_process": True,
    "nonoverlap": True,
    "distinct_effective_work": True,
    "same_host_boot": True,
}


def validate_qualification(qualification, cell, *, scorer=None, plan=None):
    """Check qualification structure and cell bindings, not its authority or truth."""
    if (
        isinstance(qualification, dict)
        and qualification.get("format") == "release-qualification-v4"
    ):
        return _validate_registry_qualification(qualification, cell, scorer, plan)
    if not isinstance(qualification, dict) or set(qualification) != _QUALIFICATION_KEYS:
        return ["invalid qualification fields"]
    reasons = _qualification_bindings(qualification, cell)
    if qualification["format"] != "release-qualification-v3":
        reasons.append("incorrect qualification format")
    if not isinstance(cell, dict):
        return reasons
    metrics, rules = (
        qualification["required_metrics"],
        qualification["observation_rules"],
    )
    if (
        not isinstance(metrics, list)
        or not metrics
        or any(
            not isinstance(metric, str)
            or re.fullmatch(r"[a-z0-9][a-z0-9-]{0,127}", metric) is None
            for metric in metrics
        )
        or metrics != sorted(set(metrics))
    ):
        return reasons + ["invalid required metrics"]
    if not isinstance(rules, dict) or set(rules) != set(metrics):
        return reasons + ["observation rules do not match metrics"]
    for metric, rule in rules.items():
        if (
            not isinstance(rule, dict)
            or set(rule) != {"scope", "source", "minimum_count"}
            or rule["scope"] not in ("class", "run")
            or not isinstance(rule["source"], str)
            or not rule["source"]
            or type(rule["minimum_count"]) is not int
            or rule["minimum_count"] < 0
        ):
            reasons.append(f"invalid observation rule for {metric}")
    return reasons


def _qualification_bindings(qualification, cell):
    """Validate fields shared by both diagnostic qualification formats."""
    reasons = []
    if not isinstance(cell, dict):
        return ["invalid manifest cell"]
    for key in (
        "family",
        "case",
        "load",
        "geometry",
        "controls",
        "classes",
        "objective",
    ):
        if key not in cell or not _same(qualification[key], cell[key]):
            reasons.append(f"qualification {key} mismatch")
    for key in ("calibration_evidence_sha256", "calibration_manifest_sha256"):
        if not _digest(qualification[key]):
            reasons.append(f"invalid {key}")
    if not _same(qualification["independence_rules"], _INDEPENDENCE):
        reasons.append("invalid independence rules")
    return reasons


def _validate_registry_qualification(qualification, cell, scorer, plan):
    """Fail closed unless a trusted caller supplies the independently bound plan."""
    import metric_registry

    keys = (_QUALIFICATION_KEYS - {"required_metrics", "observation_rules"}) | {
        "metric_registry",
        "metric_requirements",
    }
    if set(qualification) != keys:
        return ["invalid qualification fields"]
    reasons = _qualification_bindings(qualification, cell)
    if not isinstance(cell, dict):
        return reasons
    if qualification["metric_registry"] != metric_registry.VERSION:
        reasons.append("unsupported metric registry")
    try:
        if scorer is None or plan is None:
            raise ValueError("missing independently bound plan")
        for key in ("case", "load", "classes", "objective"):
            if not _same(plan[key], cell[key]):
                raise ValueError("plan cell mismatch")
        if not _same(
            plan["primary"][0]["arm_descriptor"]["geometry"], cell["geometry"]
        ):
            raise ValueError("plan geometry mismatch")
        if not _same(plan["settings"], cell["controls"]):
            raise ValueError("plan controls mismatch")
        expected = metric_registry.derive(scorer, plan)
        if not _same(qualification["metric_requirements"], expected):
            reasons.append("metric requirements differ from registry")
    except (AttributeError, KeyError, TypeError, ValueError, IndexError):
        reasons.append("invalid independently bound plan")
    return reasons


def validate_evidence_index(index, manifest_sha256, descriptor_sha256s):
    """Check ordered descriptor pins; the caller must resolve and hash every path."""
    if not isinstance(index, dict) or set(index) != {
        "format",
        "manifest_sha256",
        "entries",
    }:
        return ["invalid evidence index fields"]
    reasons = []
    if index["format"] != "release-evidence-index-v3":
        reasons.append("incorrect evidence index format")
    if not _digest(manifest_sha256) or index["manifest_sha256"] != manifest_sha256:
        reasons.append("evidence index manifest mismatch")
    entries = index["entries"]
    if not isinstance(entries, list):
        return reasons + ["evidence entries must be an array"]
    hashes, paths = [], []
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) != {"path", "sha256"}:
            reasons.append("invalid evidence index entry")
            continue
        path = entry["path"]
        if (
            not isinstance(path, str)
            or not path
            or path.startswith("/")
            or "\\" in path
            or any(part in ("", ".", "..") for part in path.split("/"))
        ):
            reasons.append("invalid evidence path")
        else:
            paths.append(path)
        if not _digest(entry["sha256"]):
            reasons.append("invalid evidence digest")
        hashes.append(entry["sha256"])
    if len(set(paths)) != len(paths):
        reasons.append("duplicate evidence path")
    if not isinstance(descriptor_sha256s, list) or hashes != descriptor_sha256s:
        reasons.append("evidence descriptor order or digest mismatch")
    return reasons


def validate_score_plan(
    scorer,
    plan_bytes,
    plan_sha256,
    cell,
    phase,
    expected_cell,
    build,
    *,
    synthetic_test=False,
):
    """Validate pinned plan bytes and return the frozen scorer input.

    The caller independently authenticates the cell identity and build.
    A synthetic plan is accepted only for test logic and never qualifies a
    release. Family-to-fixture and other absent projections require separate
    qualification; passing this function does not establish them.
    """
    from decimal import Decimal

    if (
        type(plan_bytes) is not bytes
        or not _digest(plan_sha256)
        or hashlib.sha256(plan_bytes).hexdigest() != plan_sha256
    ):
        raise ValueError("score plan byte pin mismatch")
    if (
        not isinstance(cell, dict)
        or cell.get("score_plan_sha256") != plan_sha256
        or not isinstance(expected_cell, tuple)
        or len(expected_cell) != 3
        or any(not isinstance(value, str) or not value for value in expected_cell)
        or tuple(cell.get(key) for key in ("family", "case", "load")) != expected_cell
    ):
        raise ValueError("score plan cell mismatch")
    if phase not in ("calibration", "held-out") or type(synthetic_test) is not bool:
        raise ValueError("invalid phase or test mode")
    try:
        plan = scorer.decode_json(plan_bytes)
        plan["absolute"] = scorer.decode_json(plan_bytes, parse_float=Decimal)[
            "absolute"
        ]
        scorer.validate_plan(plan)
        adapter = "synthetic-blocks" if synthetic_test else "native-blocks"
        if plan["adapter"] != adapter:
            raise ValueError("unsupported release score adapter")
        for key in ("case", "load", "classes", "objective"):
            if not _same(plan[key], cell[key]):
                raise ValueError(f"score plan {key} mismatch")
        primary, reserve = plan["primary"], plan["reserve"]
        if (len(primary), len(reserve)) != (
            (6, 0) if phase == "calibration" else (16, 2)
        ):
            raise ValueError("score plan phase slot count mismatch")
        if phase == "held-out" and {slot["order"] for slot in reserve} != {
            "fixed-first",
            "candidate-first",
        }:
            raise ValueError("score plan reserve orders mismatch")
        if synthetic_test:
            if build is not None:
                raise ValueError("synthetic build must be null")
        elif (
            not isinstance(build, dict)
            or set(build) != {"revision", "tree", "manifest_sha256"}
            or any(
                not isinstance(build[k], str)
                or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", build[k]) is None
                for k in ("revision", "tree")
            )
            or not _digest(build["manifest_sha256"])
        ):
            raise ValueError("invalid independent build identity")
        for slot in primary + reserve:
            descriptor = slot["arm_descriptor"]
            for key, expected in (
                ("geometry", cell["geometry"]),
                ("controls", cell["controls"]),
                ("build", build),
            ):
                if not _same(descriptor[key], expected):
                    raise ValueError(f"score plan {key} mismatch")
        return plan
    except (AttributeError, KeyError, TypeError, ValueError, OverflowError) as error:
        raise ValueError("invalid score plan binding") from error


def validate_evidence(
    evidence,
    cell,
    phase,
    manifest_sha256,
    plan_sha256,
    receipts_sha256,
    build_receipt_sha256,
    plan,
    receipts,
    artifact_scope,
    capture_scope,
):
    """Check evidence bindings against independently resolved inputs.

    This is structural validation only. It does not authenticate scopes, read or
    audit captures, establish independence, or produce a scoring decision.
    """
    keys = {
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
    if not isinstance(evidence, dict) or set(evidence) != keys:
        return ["invalid evidence descriptor fields"]
    reasons = []
    if (
        evidence["format"] != "release-evidence-v3"
        or phase not in ("calibration", "held-out")
        or evidence["phase"] != phase
    ):
        reasons.append("evidence format or phase mismatch")
    if not isinstance(cell, dict):
        return reasons + ["invalid manifest cell"]
    for key in ("family", "case", "load"):
        if key not in cell or evidence[key] != cell[key]:
            reasons.append(f"evidence {key} mismatch")
    for key, expected in (
        ("manifest_sha256", manifest_sha256),
        ("score_plan_sha256", plan_sha256),
        ("receipts_sha256", receipts_sha256),
        ("build_receipt_sha256", build_receipt_sha256),
    ):
        if not _digest(expected) or evidence[key] != expected:
            reasons.append(f"evidence {key} mismatch")
    if cell.get("score_plan_sha256") != plan_sha256:
        reasons.append("manifest plan mismatch")
    qualification = cell.get("qualification_sha256") if phase == "held-out" else None
    if (phase == "held-out" and not _digest(qualification)) or evidence[
        "qualification_sha256"
    ] != qualification:
        reasons.append("evidence qualification mismatch")
    for key, expected in (
        ("artifact_scope", artifact_scope),
        ("capture_scope", capture_scope),
    ):
        if (
            not isinstance(expected, dict)
            or not expected
            or not _same(evidence[key], expected)
        ):
            reasons.append(f"evidence {key} mismatch")
    try:
        slots = plan["primary"] + plan["reserve"]
        pairs = receipts["pairs"]
        if (
            receipts["format"] != "paired-score-receipts-v1"
            or receipts["plan_sha256"] != plan_sha256
        ):
            raise ValueError("receipts plan mismatch")
        attempts = evidence["attempts"]
        if not isinstance(attempts, list) or len(attempts) != len(slots):
            raise ValueError("attempt count mismatch")
        if set(pairs) - {slot["id"] for slot in slots}:
            raise ValueError("undeclared receipt")
        for attempt, slot in zip(attempts, slots):
            if not isinstance(attempt, dict) or set(attempt) != {
                "slot_id",
                "order",
                "descriptor_sha256",
                "fixed_sha256",
                "candidate_sha256",
            }:
                raise ValueError("invalid attempt fields")
            if (
                attempt["slot_id"] != slot["id"]
                or attempt["order"] != slot["order"]
                or attempt["descriptor_sha256"] != slot["ledger_sha256"]
                or not _digest(attempt["descriptor_sha256"])
            ):
                raise ValueError("attempt plan mismatch")
            receipt = pairs.get(slot["id"], {})
            for arm in ("fixed", "candidate"):
                source = receipt.get(arm)
                sha = None if source is None else source["sha256"]
                if (sha is not None and not _digest(sha)) or attempt[
                    f"{arm}_sha256"
                ] != sha:
                    raise ValueError("attempt capture mismatch")
    except (AttributeError, KeyError, TypeError, ValueError) as error:
        reasons.append(str(error) or "invalid plan or receipts")
    return reasons


def _copy_capture(directory_fd, path, expected_sha256, max_bytes, sink):
    """Copy a pinned regular file beneath a trusted open directory to a sink.

    The caller independently authenticates the directory, digest and size bound.
    Every path component is opened without following symlinks. The descriptor,
    file metadata, reopened path, length and digest are checked after copying.
    The caller owns directory_fd. Unsupported platforms fail closed.
    """
    if (
        not isinstance(path, str)
        or not path
        or path.startswith("/")
        or chr(92) in path
        or "\x00" in path
        or any(part in ("", ".", "..") for part in path.split("/"))
    ):
        raise ValueError("invalid capture path")
    if not _digest(expected_sha256) or type(max_bytes) is not int or max_bytes < 0:
        raise ValueError("invalid capture digest or bound")
    if not all(
        hasattr(os, name) for name in ("O_DIRECTORY", "O_NOFOLLOW", "O_NONBLOCK")
    ):
        raise ValueError("safe descriptor-relative reading unsupported")
    if not stat.S_ISDIR(os.fstat(directory_fd).st_mode):
        raise ValueError("trusted descriptor is not a directory")
    parts = path.split("/")
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK

    def identity(info):
        return (
            info.st_dev,
            info.st_ino,
            info.st_mode,
            info.st_size,
            info.st_mtime_ns,
            info.st_ctime_ns,
        )

    def open_path(stack):
        parent = directory_fd
        directories = []
        for part in parts[:-1]:
            child = os.open(part, flags | os.O_DIRECTORY, dir_fd=parent)
            stack.callback(os.close, child)
            info = os.fstat(child)
            directories.append((info.st_dev, info.st_ino))
            parent = child
        child = os.open(parts[-1], flags, dir_fd=parent)
        stack.callback(os.close, child)
        return child, directories

    with ExitStack() as stack:
        fd, directories = open_path(stack)
        before = os.fstat(fd)
        if not stat.S_ISREG(before.st_mode):
            raise ValueError("capture is not a regular file")
        if before.st_size > max_bytes:
            raise ValueError("capture exceeds size bound")
        length = 0
        digest = hashlib.sha256()
        while True:
            chunk = os.read(fd, min(65536, max_bytes - length + 1))
            if not chunk:
                break
            length += len(chunk)
            if length > max_bytes:
                raise ValueError("capture exceeds size bound")
            digest.update(chunk)
            sink.write(chunk)
        after = os.fstat(fd)
        reopened, new_directories = open_path(stack)
        current = os.fstat(reopened)
        if (
            identity(before) != identity(after)
            or identity(before) != identity(current)
            or directories != new_directories
            or length != before.st_size
        ):
            raise ValueError("capture changed during read")
        if digest.hexdigest() != expected_sha256:
            raise ValueError("capture digest mismatch")
        return length


def read_capture_snapshot(directory_fd, path, expected_sha256, max_bytes):
    """Read a pinned capture into immutable memory with a per-file bound."""
    with io.BytesIO() as sink:
        _copy_capture(directory_fd, path, expected_sha256, max_bytes, sink)
        return sink.getvalue()


def score_verified_spool(
    scorer,
    plan,
    receipts,
    directory_fd,
    capture_pins,
    max_capture_bytes,
    max_total_bytes,
):
    """Replay pinned captures from a bounded private spool; return v1 report.

    capture_pins maps (slot, arm) to independently authenticated SHA-256 values.
    Caller authenticates the input directory and both byte bounds. The scorer
    must be the frozen whole-arm scorer; this is not a release qualification.
    The spool exists only during this call; source paths are never passed to it.
    """
    if not isinstance(plan, dict) or plan.get("adapter") not in (
        "native-blocks",
        "synthetic-blocks",
    ):
        raise ValueError("only whole-arm adapters are supported")
    if (
        not isinstance(receipts, dict)
        or not isinstance(receipts.get("pairs"), dict)
        or not isinstance(capture_pins, dict)
        or type(max_capture_bytes) is not int
        or type(max_total_bytes) is not int
        or min(max_capture_bytes, max_total_bytes) < 0
    ):
        raise ValueError("invalid receipts, pins or bounds")
    copied = dict(receipts)
    copied["pairs"] = {}
    used = set()
    total = 0
    with tempfile.TemporaryDirectory(prefix="sched-flow-score-") as temporary:
        directory = Path(temporary)
        for slot, receipt in receipts["pairs"].items():
            if not isinstance(slot, str) or not isinstance(receipt, dict):
                raise ValueError("invalid receipt")
            copied_receipt = dict(receipt)
            for arm in ("fixed", "candidate"):
                if arm not in receipt:
                    continue
                source = receipt[arm]
                key = (slot, arm)
                if (
                    not isinstance(source, dict)
                    or set(source) != {"path", "sha256"}
                    or not _digest(capture_pins.get(key))
                    or source["sha256"] != capture_pins[key]
                ):
                    raise ValueError("capture receipt differs from independent pin")
                name = f"capture-{len(used)}"
                target = directory / name
                with target.open("xb") as sink:
                    total += _copy_capture(
                        directory_fd,
                        source["path"],
                        capture_pins[key],
                        min(max_capture_bytes, max_total_bytes - total),
                        sink,
                    )
                target.chmod(0o400)
                copied_receipt[arm] = {"path": name, "sha256": capture_pins[key]}
                used.add(key)
            copied["pairs"][slot] = copied_receipt
        if set(capture_pins) != used:
            raise ValueError("unreferenced capture pin")
        return scorer.score(plan, copied, directory)


def score_verified_snapshots(scorer, plan, receipts, captures):
    """Run the frozen whole-arm scorer on immutable capture byte snapshots.

    captures maps each (slot ID, arm) to bytes independently read and pinned by
    the caller. Receipt paths are discarded. The scorer argument must be the
    imported frozen paired-score module; this function returns its comparison
    report unchanged and does not establish release authorization or qualification.
    Missing captures remain missing. This function performs no filesystem I/O.
    """
    import hashlib
    import io

    if not isinstance(plan, dict) or plan.get("adapter") not in (
        "native-blocks",
        "synthetic-blocks",
    ):
        raise ValueError("only whole-arm adapters are supported")
    if not isinstance(receipts, dict) or not isinstance(captures, dict):
        raise ValueError("invalid receipts or captures")
    pairs = receipts.get("pairs")
    if not isinstance(pairs, dict):
        raise ValueError("invalid receipt pairs")
    copied = dict(receipts)
    copied["pairs"] = {}
    streams = {}
    used = set()
    for slot, receipt in pairs.items():
        if not isinstance(slot, str) or not isinstance(receipt, dict):
            raise ValueError("invalid receipt")
        copied_receipt = dict(receipt)
        for arm in ("fixed", "candidate"):
            if arm not in receipt:
                continue
            source = receipt[arm]
            key = (slot, arm)
            if not isinstance(source, dict) or set(source) != {"path", "sha256"}:
                raise ValueError("invalid capture receipt")
            data = captures.get(key)
            if not isinstance(data, bytes) or not _digest(source["sha256"]):
                raise ValueError("missing capture snapshot or pin")
            if hashlib.sha256(data).hexdigest() != source["sha256"]:
                raise ValueError("capture snapshot digest mismatch")
            name = f"capture-{len(streams)}"
            streams[name] = data
            copied_receipt[arm] = {"path": name, "sha256": source["sha256"]}
            used.add(key)
        copied["pairs"][slot] = copied_receipt
    if set(captures) != used:
        raise ValueError("unreferenced capture snapshot")

    class Snapshot:
        def __init__(self, data):
            self.data = data

        def open(self, mode):
            if mode != "rb":
                raise ValueError("snapshot is read-only")
            return io.BytesIO(self.data)

    class Directory:
        def __truediv__(self, name):
            if name not in streams:
                raise FileNotFoundError(name)
            return Snapshot(streams[name])

    return scorer.score(plan, copied, Directory())


def derive_coverage(v2_manifest, designs):
    """Derive ordered cells and unresolved families from the frozen v2 planner.

    ``designs`` must be the independently verified output of the v2 planning
    function for the v2 laboratory LLC. Unsupported geometries remain required;
    an absent geometry, including the current SMT trial, is not invented.
    This function establishes neither qualification nor operating points.
    """
    loads = ("nominal", "near-knee", "overload")
    families = []
    rows = v2_manifest.get("workloads") if isinstance(v2_manifest, dict) else None
    if (
        not isinstance(rows, list)
        or any(not isinstance(row, dict) for row in rows)
        or tuple(row.get("family") for row in rows) != FAMILIES
    ):
        rows = []
    by_family = {row["family"]: row for row in rows}
    for family in FAMILIES:
        reasons = []
        cells = []
        row = by_family.get(family)
        design = (
            designs.get(row.get("sample_family"))
            if isinstance(designs, dict) and row
            else None
        )
        if not isinstance(design, dict):
            reasons.append("missing v2 family or planner design")
        else:
            entries = design.get("geometries")
            if not isinstance(entries, list) or not entries:
                reasons.append("no release geometry in v2 planner")
            else:
                cases = {}
                for entry in entries:
                    if not isinstance(entry, dict):
                        reasons.append("invalid planner geometry")
                        continue
                    parts = (
                        entry.get("fixture"),
                        entry.get("cache"),
                        entry.get("working_set"),
                    )
                    if (
                        not isinstance(parts[0], str)
                        or not parts[0]
                        or any(
                            value is not None
                            and (not isinstance(value, str) or not value)
                            for value in parts[1:]
                        )
                        or entry.get("load") not in loads
                    ):
                        reasons.append("invalid planner geometry")
                        continue
                    case = "/".join(value for value in parts if value is not None)
                    available = cases.setdefault(case, [])
                    if entry["load"] in available:
                        reasons.append(f"duplicate planner load for {case}")
                    available.append(entry["load"])
                for case, actual_loads in cases.items():
                    if tuple(actual_loads) != loads:
                        reasons.append(
                            f"incomplete or unordered planner loads for {case}"
                        )
                    cells.extend((family, case, load) for load in loads)
                if not cases:
                    reasons.append("no usable planner cases")
        families.append({"family": family, "cells": cells, "reasons": reasons})
    return {
        "families": families,
        "cells": [cell for family in families for cell in family["cells"]],
    }


def aggregate_comparisons(coverage, reports):
    """Aggregate frozen v1 comparison reports without declaring eligibility.

    The caller must bind and audit each report independently. A comparison
    failure is diagnostic here; this is not a release-score-v3 report. All
    release eligibility remains inconclusive, including synthetic reports.
    The complete source report is retained for attempt and reserve inspection.
    """
    if not isinstance(coverage, dict) or not isinstance(reports, dict):
        raise ValueError("invalid coverage or reports")
    families = coverage.get("families")
    if (
        not isinstance(families, list)
        or len(families) != len(FAMILIES)
        or any(not isinstance(item, dict) for item in families)
        or tuple(item.get("family") for item in families) != FAMILIES
    ):
        raise ValueError("coverage must retain all nine families")
    result = []
    expected = []
    problems = False
    for family in families:
        cells = family.get("cells")
        reasons = family.get("reasons")
        if not isinstance(cells, list) or not isinstance(reasons, list):
            raise ValueError("invalid family coverage")
        family_cells = []
        problems |= bool(reasons) or not cells
        for key in cells:
            if (
                not isinstance(key, tuple)
                or len(key) != 3
                or key[0] != family["family"]
                or any(not isinstance(part, str) or not part for part in key)
                or key in expected
            ):
                raise ValueError("invalid or duplicate coverage cell")
            expected.append(key)
            report = reports.get(key)
            comparison = "inconclusive"
            if (
                isinstance(report, dict)
                and report.get("format") == "paired-score-report-v1"
                and report.get("case") == key[1]
                and report.get("load") == key[2]
                and report.get("status") in ("pass", "fail", "inconclusive")
            ):
                comparison = report["status"]
            else:
                problems = True
            family_cells.append(
                {
                    "family": key[0],
                    "case": key[1],
                    "load": key[2],
                    "comparison_status": comparison,
                    "report": report,
                }
            )
        result.append(
            {
                "family": family["family"],
                "reasons": list(reasons),
                "cells": family_cells,
            }
        )
    if set(reports) != set(expected):
        problems = True
    statuses = [
        cell["comparison_status"] for family in result for cell in family["cells"]
    ]
    comparison = (
        "fail"
        if "fail" in statuses
        else (
            "inconclusive"
            if problems or "inconclusive" in statuses or not statuses
            else "pass"
        )
    )
    return {
        "comparison_status": comparison,
        "eligibility_status": "inconclusive",
        "families": result,
    }


def check_matrix_independence(attempts, expected_attempts, unused_reserves):
    """Diagnose reuse across audited attempts; never establish release eligibility.

    Each item is (cell tuple, slot, native audited pair, effective block digests,
    arm observations). The caller must independently authenticate the audits,
    block digests and observations, including their association with each capture.
    Each arm observation is an ordered list, one independently bound record per
    audited block, of {host_id, boot_id, process_id, start_ns, end_ns} for the
    full process lifetime; these are external observations,
    not capture-supplied claims. The
    frozen native audit does not itself establish process or host identity.
    expected_attempts is the independently derived ordered list of
    (cell, slot, kind), where kind is primary or reserve. unused_reserves is
    the independently authenticated set of (cell, slot) reserve identities
    confirmed never started. It cannot include a primary or a supplied attempt.
    Missing or inconsistent evidence remains
    unresolved. An empty reason list is not a qualification or release decision.
    """
    reasons = []
    seen_attempts, block_owners, process_owners = set(), {}, {}
    actual_attempts = []
    if (
        not isinstance(expected_attempts, list)
        or not expected_attempts
        or any(
            not isinstance(x, tuple)
            or len(x) != 3
            or not isinstance(x[0], tuple)
            or len(x[0]) != 3
            or any(not isinstance(v, str) or not v for v in x[0])
            or not isinstance(x[1], str)
            or not x[1]
            or x[2] not in ("primary", "reserve")
            for x in expected_attempts
        )
        or len({(x[0], x[1]) for x in expected_attempts}) != len(expected_attempts)
    ):
        return ["invalid independent expected attempts"]
    intervals, host_boot = [], set()
    if not isinstance(attempts, list) or not attempts:
        return ["missing audited attempts"]
    if not isinstance(unused_reserves, set) or not unused_reserves <= {
        (cell, slot) for cell, slot, kind in expected_attempts if kind == "reserve"
    }:
        return ["invalid independently authenticated unused reserves"]
    for item in attempts:
        if not isinstance(item, tuple) or len(item) != 5:
            reasons.append("invalid audited attempt")
            continue
        cell, slot, pair, blocks, observations = item
        if (
            not isinstance(cell, tuple)
            or len(cell) != 3
            or any(not isinstance(x, str) or not x for x in cell)
            or not isinstance(slot, str)
            or not slot
        ):
            reasons.append("invalid attempt identity")
            continue
        key = (cell, slot)
        actual_attempts.append(key)
        if key in seen_attempts:
            reasons.append(f"{key}: duplicate attempt")
            continue
        seen_attempts.add(key)
        if (
            not isinstance(pair, dict)
            or not isinstance(pair.get("arm_descriptor"), dict)
            or pair["arm_descriptor"].get("adapter") != "native-blocks"
            or pair.get("order") not in ("fixed-first", "candidate-first")
            or not isinstance(pair.get("arms"), dict)
            or not isinstance(pair["arm_descriptor"].get("geometry"), dict)
            or type(pair["arm_descriptor"]["geometry"].get("blocks")) is not int
            or not isinstance(blocks, (list, tuple))
            or not blocks
            or pair["arm_descriptor"]["geometry"]["blocks"] != len(blocks)
            or any(not _digest(x) for x in blocks)
        ):
            reasons.append(f"{key}: missing audit or effective blocks")
            continue
        effective = hashlib.sha256(
            b"".join(bytes.fromhex(x) for x in sorted(blocks))
        ).hexdigest()
        arms = pair["arms"]
        for arm in ("fixed", "candidate"):
            audit = arms.get(arm)
            if (
                not isinstance(audit, dict)
                or audit.get("matched") is not True
                or audit.get("observed_effective_work_sha256") != effective
            ):
                reasons.append(
                    f"{key}/{arm}: missing or mismatched native effective-work audit"
                )
        for block in set(blocks):
            owner = block_owners.setdefault(block, key)
            if owner != key:
                reasons.append(f"{key}: effective block reused from {owner}")
        if not isinstance(observations, dict) or set(observations) != {
            "fixed",
            "candidate",
        }:
            reasons.append(f"{key}: missing independent arm observations")
            continue
        arm_lifetimes = {}
        for arm in ("fixed", "candidate"):
            records = observations[arm]
            if not isinstance(records, list) or len(records) != len(blocks):
                reasons.append(f"{key}/{arm}: missing independent block observations")
                continue
            valid = True
            for index, obs in enumerate(records):
                if (
                    not isinstance(obs, dict)
                    or set(obs)
                    != {"host_id", "boot_id", "process_id", "start_ns", "end_ns"}
                    or any(
                        not isinstance(obs[x], str) or not obs[x]
                        for x in ("host_id", "boot_id", "process_id")
                    )
                    or type(obs["start_ns"]) is not int
                    or type(obs["end_ns"]) is not int
                    or obs["start_ns"] < 0
                    or obs["end_ns"] <= obs["start_ns"]
                ):
                    reasons.append(
                        f"{key}/{arm}/{index}: missing independent process, host, boot or interval"
                    )
                    valid = False
                    continue
                host = (obs["host_id"], obs["boot_id"])
                host_boot.add(host)
                process = (*host, obs["process_id"])
                owner = process_owners.setdefault(process, (key, arm, index))
                if owner != (key, arm, index):
                    reasons.append(f"{key}/{arm}/{index}: process reused from {owner}")
                intervals.append(
                    (host, obs["start_ns"], obs["end_ns"], key, f"{arm}/{index}")
                )
            if not valid:
                continue
            arm_lifetimes[arm] = (
                min(obs["start_ns"] for obs in records),
                max(obs["end_ns"] for obs in records),
            )
            audit = arms.get(arm)
            if (
                not isinstance(audit, dict)
                or type(audit.get("started_monotonic_ns")) is not int
                or type(audit.get("finished_monotonic_ns")) is not int
                or audit["started_monotonic_ns"] >= audit["finished_monotonic_ns"]
                or not (
                    records[0]["start_ns"]
                    <= audit["started_monotonic_ns"]
                    < records[0]["end_ns"]
                    and records[-1]["start_ns"]
                    < audit["finished_monotonic_ns"]
                    <= records[-1]["end_ns"]
                )
                or any(
                    records[i]["start_ns"] > records[i + 1]["start_ns"]
                    for i in range(len(records) - 1)
                )
            ):
                reasons.append(
                    f"{key}/{arm}: block lifetimes do not cover ordered native audit boundaries"
                )
        if len(arm_lifetimes) == 2:
            first, second = (
                ("fixed", "candidate")
                if pair["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
            if arm_lifetimes[first][1] > arm_lifetimes[second][0]:
                reasons.append(f"{key}: arm execution order differs from frozen order")
    expected_captured = [
        (cell, slot)
        for cell, slot, _ in expected_attempts
        if (cell, slot) not in unused_reserves
    ]
    if actual_attempts != expected_captured:
        reasons.append("attempt order or coverage differs from independent plan")
    if len(host_boot) > 1:
        reasons.append("host or boot differs across attempts")
    intervals.sort(key=lambda x: (x[0], x[1], x[2]))
    frontier = {}
    for host, start, end, key, arm in intervals:
        previous = frontier.get(host)
        if previous and start < previous[0]:
            reasons.append(f"{key}/{arm}: execution overlaps {previous[1]}")
        if previous is None or end > previous[0]:
            frontier[host] = (end, (key, arm))
    envelopes = {}
    for host, start, end, key, _ in intervals:
        identity = (host, key)
        previous = envelopes.get(identity)
        envelopes[identity] = (
            (min(start, previous[0]), max(end, previous[1]))
            if previous
            else (start, end)
        )
    frontier = {}
    for (host, key), (start, end) in sorted(
        envelopes.items(), key=lambda item: (item[0][0], item[1][0], item[1][1])
    ):
        previous = frontier.get(host)
        if previous and start < previous[0]:
            reasons.append(f"{key}: pair execution overlaps {previous[1]}")
        if previous is None or end > previous[0]:
            frontier[host] = (end, key)
    return reasons


def replay_cell(
    *,
    scorer,
    evidence_bytes,
    evidence_sha256,
    plan_bytes,
    plan_sha256,
    receipts_bytes,
    receipts_sha256,
    cell,
    phase,
    expected_cell,
    manifest_sha256,
    build_receipt_sha256,
    build,
    artifact_scope,
    capture_scope,
    arm_binary_roles,
    directory_fd,
    capture_pins,
    max_capture_bytes,
    max_total_bytes,
    synthetic_test=False,
):
    """Replay one independently pinned cell and return the v1 report unchanged.

    Callers authenticate all digest pins, cell, build and scopes independently.
    capture_pins covers every planned (slot, arm), using None for independently
    confirmed missing captures. Native arm_binary_roles maps each arm to its
    independently authenticated build receipt binary role. Synthetic mode is
    test-only and cannot establish release qualification or authority. It uses
    the same capture scope schema but permits empty binary role maps and no
    native build identity.
    """
    for raw, pin in (
        (evidence_bytes, evidence_sha256),
        (receipts_bytes, receipts_sha256),
    ):
        if (
            type(raw) is not bytes
            or not _digest(pin)
            or hashlib.sha256(raw).hexdigest() != pin
        ):
            raise ValueError("input byte pin mismatch")
    try:
        evidence = scorer.decode_json(evidence_bytes.decode("utf-8"))
        receipts = scorer.decode_json(receipts_bytes)
        plan = validate_score_plan(
            scorer,
            plan_bytes,
            plan_sha256,
            cell,
            phase,
            expected_cell,
            build,
            synthetic_test=synthetic_test,
        )
        if (
            not isinstance(receipts, dict)
            or set(receipts) != {"format", "plan_sha256", "pairs"}
            or not isinstance(receipts["pairs"], dict)
        ):
            raise ValueError("invalid receipt fields")
        slots = plan["primary"] + plan["reserve"]
        allowed = {slot["id"]: slot for slot in slots}
        if set(receipts["pairs"]) - set(allowed):
            raise ValueError("undeclared receipt")
        for slot, receipt in receipts["pairs"].items():
            if (
                not isinstance(receipt, dict)
                or not set(receipt) <= {"order", "fixed", "candidate"}
                or receipt.get("order") != allowed[slot]["order"]
            ):
                raise ValueError("invalid receipt")
            for arm in ("fixed", "candidate"):
                if arm in receipt:
                    source = receipt[arm]
                    if (
                        not isinstance(source, dict)
                        or set(source) != {"path", "sha256"}
                        or not isinstance(source["path"], str)
                        or not _digest(source["sha256"])
                    ):
                        raise ValueError("invalid arm receipt")
        keys = {(slot["id"], arm) for slot in slots for arm in ("fixed", "candidate")}
        if not isinstance(capture_pins, dict) or set(capture_pins) != keys:
            raise ValueError("incomplete independent capture pins")
        for slot, arm in keys:
            source = receipts["pairs"].get(slot, {}).get(arm)
            observed = None if source is None else source["sha256"]
            pin = capture_pins[(slot, arm)]
            if (pin is not None and not _digest(pin)) or observed != pin:
                raise ValueError("capture differs from independent pin")
        capture_fields = {
            "host_id",
            "boot_id",
            "cgroup_id",
            "cpus",
            "memory_max_bytes",
            "memory_swap_max_bytes",
            "scratch_max_bytes",
            "network",
        }
        if not isinstance(capture_scope, dict) or set(capture_scope) != capture_fields:
            raise ValueError("invalid independent capture scope fields")
        for name in ("host_id", "boot_id", "cgroup_id"):
            value = capture_scope[name]
            if (
                not isinstance(value, str)
                or re.fullmatch(r"[a-z0-9][a-z0-9-]{0,127}", value) is None
            ):
                raise ValueError("invalid capture scope identifier")
        cpus = capture_scope["cpus"]
        if (
            not isinstance(cpus, list)
            or not cpus
            or any(type(cpu) is not int or cpu < 0 for cpu in cpus)
            or cpus != sorted(set(cpus))
        ):
            raise ValueError("invalid capture CPU scope")
        for name in ("memory_max_bytes", "memory_swap_max_bytes", "scratch_max_bytes"):
            if type(capture_scope[name]) is not int or capture_scope[name] < 0:
                raise ValueError("invalid capture resource bound")
        network = (
            "private-netns-ipv4-loopback"
            if expected_cell[0] == "ordinary-tcp"
            else "none"
        )
        if capture_scope["network"] != network:
            raise ValueError("invalid capture network scope")
        if not synthetic_test:
            if (
                not isinstance(artifact_scope, dict)
                or set(artifact_scope)
                != {"revision", "tree", "binaries", "dependencies"}
                or artifact_scope["revision"] != build["revision"]
                or artifact_scope["tree"] != build["tree"]
                or any(
                    not isinstance(artifact_scope[k], dict)
                    or not artifact_scope[k]
                    or any(
                        not isinstance(role, str) or not role or not _digest(pin)
                        for role, pin in artifact_scope[k].items()
                    )
                    for k in ("binaries", "dependencies")
                )
                or not isinstance(arm_binary_roles, dict)
                or set(arm_binary_roles) != {"fixed", "candidate"}
            ):
                raise ValueError("invalid independent artifact scope")
            for slot in slots:
                for arm in ("fixed", "candidate"):
                    role = arm_binary_roles[arm]
                    if (
                        not isinstance(role, str)
                        or role not in artifact_scope["binaries"]
                        or slot["arm_descriptor"]["arms"][arm]["binary_sha256"]
                        != artifact_scope["binaries"][role]
                    ):
                        raise ValueError("arm binary role mismatch")
        elif arm_binary_roles != {}:
            raise ValueError("synthetic mode has no binary roles")
        reasons = validate_evidence(
            evidence,
            cell,
            phase,
            manifest_sha256,
            plan_sha256,
            receipts_sha256,
            build_receipt_sha256,
            plan,
            receipts,
            artifact_scope,
            capture_scope,
        )
        if reasons:
            raise ValueError("; ".join(reasons))
        present = {key: pin for key, pin in capture_pins.items() if pin is not None}
        return score_verified_spool(
            scorer,
            plan,
            receipts,
            directory_fd,
            present,
            max_capture_bytes,
            max_total_bytes,
        )
    except (AttributeError, KeyError, TypeError, OverflowError) as error:
        raise ValueError("invalid cell replay input") from error


def replay_indexed_cells(
    *,
    scorer,
    manifest_bytes,
    manifest_sha256,
    index_bytes,
    index_sha256,
    phase,
    expected_cells,
    descriptor_sha256s,
    cell_inputs,
):
    """Replay ordered cells after checking independently authenticated bindings.

    The caller is the trusted resolver and authenticates both root pins, the
    phase, ordered cells, descriptor pins and every per-cell input, and keeps
    them immutable for the duration of this call. Index paths
    are checked as locators only and are never opened here. This diagnostic
    mapping is neither a matrix score nor evidence of release eligibility.
    """

    def decode(raw, pin):
        if (
            type(raw) is not bytes
            or not _digest(pin)
            or hashlib.sha256(raw).hexdigest() != pin
        ):
            raise ValueError("root byte pin mismatch")
        try:
            return scorer.decode_json(raw.decode("utf-8"))
        except (UnicodeError, ValueError, TypeError) as error:
            raise ValueError("invalid root JSON") from error

    manifest = decode(manifest_bytes, manifest_sha256)
    index = decode(index_bytes, index_sha256)
    if (
        phase not in ("calibration", "held-out")
        or not isinstance(expected_cells, list)
        or not expected_cells
        or any(
            not isinstance(key, tuple)
            or len(key) != 3
            or any(not isinstance(part, str) or not part for part in key)
            for key in expected_cells
        )
        or len(set(expected_cells)) != len(expected_cells)
    ):
        raise ValueError("invalid independent phase or cell coverage")
    fmt = (
        "release-calibration-manifest-v3"
        if phase == "calibration"
        else "release-manifest-v3"
    )
    if (
        not isinstance(manifest, dict)
        or manifest.get("format") != fmt
        or not isinstance(manifest.get("cells"), list)
        or len(manifest["cells"]) != len(expected_cells)
    ):
        raise ValueError("invalid phase manifest binding")
    if (
        not isinstance(descriptor_sha256s, list)
        or len(descriptor_sha256s) != len(expected_cells)
        or any(not _digest(pin) for pin in descriptor_sha256s)
        or len(set(descriptor_sha256s)) != len(descriptor_sha256s)
    ):
        raise ValueError("invalid descriptor coverage")
    reasons = validate_evidence_index(index, manifest_sha256, descriptor_sha256s)
    if reasons:
        raise ValueError("invalid evidence index: " + "; ".join(reasons))
    if not isinstance(cell_inputs, list) or len(cell_inputs) != len(expected_cells):
        raise ValueError("cell input coverage mismatch")
    # Check every descriptor and its cell binding before opening any capture.
    for key, cell, pin, inputs in zip(
        expected_cells, manifest["cells"], descriptor_sha256s, cell_inputs
    ):
        if (
            not isinstance(cell, dict)
            or tuple(cell.get(name) for name in ("family", "case", "load")) != key
            or not isinstance(inputs, dict)
            or inputs.get("expected_cell") != key
            or not _same(inputs.get("cell"), cell)
            or inputs.get("phase") != phase
            or inputs.get("manifest_sha256") != manifest_sha256
            or inputs.get("evidence_sha256") != pin
        ):
            raise ValueError("cell or descriptor binding mismatch")
        evidence = decode(inputs.get("evidence_bytes"), pin)
        if (
            not isinstance(evidence, dict)
            or evidence.get("phase") != phase
            or evidence.get("manifest_sha256") != manifest_sha256
            or tuple(evidence.get(name) for name in ("family", "case", "load")) != key
        ):
            raise ValueError("descriptor phase or cell mismatch")
        if "scorer" in inputs:
            raise ValueError("unexpected cell scorer")
    return {
        key: replay_cell(scorer=scorer, **inputs)
        for key, inputs in zip(expected_cells, cell_inputs)
    }


def validate_report_bindings(
    matrix_bytes,
    matrix_sha256,
    manifest_sha256,
    evidence_index_sha256,
    expected_cells,
    cell_reports,
    replay_reports,
    cell_outcomes,
):
    """Verify pinned report bytes and frozen direct-replay content.

    The caller independently authenticates all pins, resolves report bytes, and
    obtains replay_reports from replay_cell over independently bound inputs.
    cell_reports maps each ordered cell tuple to (independent digest, bytes).
    cell_outcomes maps each cell to independently established {status, reasons};
    it must come from an audit, not the submitted report or replay alone.
    Only primary/reserve arm capture paths are transport locators; every other
    report field is compared. CLI source envelopes are not direct replay output
    and are rejected. The returned matrix contains submitted claims, not an
    audit or eligibility decision; native matched hard failures can only veto
    a non-fail claim, never upgrade a status.
    """

    def decode(raw, pin):
        if (
            type(raw) is not bytes
            or not _digest(pin)
            or hashlib.sha256(raw).hexdigest() != pin
        ):
            raise ValueError("report byte pin mismatch")

        def pairs(items):
            result = {}
            for key, value in items:
                if key in result:
                    raise ValueError("duplicate report member")
                result[key] = value
            return result

        def invalid_constant(value):
            raise ValueError("non-finite report number")

        try:
            return json.loads(
                raw.decode("utf-8"),
                object_pairs_hook=pairs,
                parse_constant=invalid_constant,
            )
        except (UnicodeError, json.JSONDecodeError) as error:
            raise ValueError("invalid report JSON") from error

    def comparable(report):
        # Work on an independent JSON copy, preserving all non-locator fields.
        try:
            value = json.loads(json.dumps(report, allow_nan=False, default=float))
            for section in ("primary", "reserve"):
                if not isinstance(value[section], list):
                    raise ValueError("invalid replay attempts")
                for attempt in value[section]:
                    arms = attempt["arms"]
                    if not isinstance(arms, dict):
                        raise ValueError("invalid replay arms")
                    for arm in arms.values():
                        if not isinstance(arm, dict):
                            raise ValueError("invalid replay arm")
                        if "path" in arm:
                            if not isinstance(arm["path"], str):
                                raise ValueError("invalid capture locator")
                            arm["path"] = "<capture-locator>"
            return value
        except (TypeError, KeyError, ValueError) as error:
            raise ValueError("invalid direct replay report") from error

    matrix = decode(matrix_bytes, matrix_sha256)
    if (
        not isinstance(matrix, dict)
        or set(matrix)
        != {"format", "manifest_sha256", "evidence_index_sha256", "cells", "status"}
        or matrix["format"] != "release-score-v3"
        or not _digest(manifest_sha256)
        or matrix["manifest_sha256"] != manifest_sha256
        or not _digest(evidence_index_sha256)
        or matrix["evidence_index_sha256"] != evidence_index_sha256
    ):
        raise ValueError("invalid matrix report or root bindings")
    if (
        not isinstance(expected_cells, list)
        or not expected_cells
        or any(
            not isinstance(cell, tuple)
            or len(cell) != 3
            or any(not isinstance(part, str) or not part for part in cell)
            for cell in expected_cells
        )
        or len(set(expected_cells)) != len(expected_cells)
    ):
        raise ValueError("invalid independent cell coverage")
    if (
        not isinstance(cell_reports, dict)
        or not isinstance(replay_reports, dict)
        or not isinstance(cell_outcomes, dict)
        or set(cell_outcomes) != set(expected_cells)
        or set(cell_reports) != set(expected_cells)
        or set(replay_reports) != set(expected_cells)
        or not isinstance(matrix["cells"], list)
        or len(matrix["cells"]) != len(expected_cells)
    ):
        raise ValueError("report coverage mismatch")
    statuses = []
    for key, row in zip(expected_cells, matrix["cells"]):
        if (
            not isinstance(row, dict)
            or set(row)
            != {"family", "case", "load", "status", "report_sha256", "reasons"}
            or tuple(row[name] for name in ("family", "case", "load")) != key
            or row["status"] not in ("pass", "fail", "inconclusive")
            or not isinstance(row["reasons"], list)
            or any(not isinstance(reason, str) for reason in row["reasons"])
        ):
            raise ValueError("invalid matrix cell or order")
        outcome = cell_outcomes[key]
        if (
            not isinstance(outcome, dict)
            or set(outcome) != {"status", "reasons"}
            or not _same(outcome, {"status": row["status"], "reasons": row["reasons"]})
        ):
            raise ValueError("cell outcome differs from independent audit")
        source = cell_reports[key]
        if not isinstance(source, tuple) or len(source) != 2:
            raise ValueError("invalid independently pinned cell report")
        pin, raw = source
        if row["report_sha256"] != pin:
            raise ValueError("cell report digest mismatch")
        report = decode(raw, pin)
        replay = replay_reports[key]
        if (
            not isinstance(report, dict)
            or not isinstance(replay, dict)
            or report.get("format") != "paired-score-report-v1"
            or report.get("case") != key[1]
            or report.get("load") != key[2]
            or "sources" in report
            or (
                isinstance(report.get("qualification"), dict)
                and "sources" in report["qualification"]
            )
            or not _same(comparable(report), comparable(replay))
        ):
            raise ValueError("cell report differs from frozen replay")
        if (
            replay.get("adapter") == "synthetic-blocks"
            and row["status"] != "inconclusive"
        ):
            raise ValueError("synthetic replay cannot establish a release outcome")
        native_hard_failure = replay.get("adapter") == "native-blocks" and any(
            arm.get("matched") is True and bool(arm.get("hard_failures"))
            for section in ("primary", "reserve")
            for attempt in replay[section]
            for arm in attempt["arms"].values()
        )
        if native_hard_failure and row["status"] != "fail":
            raise ValueError("matched native hard failure requires fail status")
        statuses.append(row["status"])
    expected_status = (
        "fail"
        if "fail" in statuses
        else "inconclusive" if "inconclusive" in statuses else "pass"
    )
    if matrix["status"] != expected_status:
        raise ValueError("matrix aggregate status mismatch")
    return matrix
