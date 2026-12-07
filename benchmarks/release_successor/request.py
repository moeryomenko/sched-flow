"""Offline request bindings; callers separately authenticate and validate inputs."""

import hashlib
import json
import math
import re


class Invalid(ValueError):
    """An offline binding or schema check failed."""


def canonical(value):
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False
    ).encode("ascii")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def parse(data):
    def pairs(items):
        obj = {}
        for key, value in items:
            if key in obj:
                raise Invalid("duplicate JSON member")
            obj[key] = value
        return obj

    def number(value):
        result = float(value)
        if not math.isfinite(result):
            raise Invalid("non-finite number")
        return result

    try:
        return json.loads(
            data.decode("utf-8"),
            object_pairs_hook=pairs,
            parse_float=number,
            parse_constant=lambda _: (_ for _ in ()).throw(
                Invalid("non-finite number")
            ),
        )
    except (UnicodeError, ValueError, RecursionError) as exc:
        raise Invalid("invalid JSON") from exc


def fields(obj, names):
    if not isinstance(obj, dict) or set(obj) != set(names.split()):
        raise Invalid("unexpected fields")
    return obj


def digest(value):
    if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{64}", value):
        raise Invalid("invalid digest")
    return value


def text(value):
    if not isinstance(value, str) or not value:
        raise Invalid("invalid identity")
    return value


def id_(value):
    if not isinstance(value, str) or not re.fullmatch(
        "[a-z0-9][a-z0-9-]{0,127}", value
    ):
        raise Invalid("invalid ID")
    return value


def natural(value):
    if type(value) is not int or not 0 <= value < 2**63:
        raise Invalid("invalid integer")
    return value


_NETWORK_FAMILIES = frozenset(
    (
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
)


def validate_network_conditions(conditions_bytes, cells, entitlement):
    """Validate the signed ordered cell projection against a trusted manifest."""
    conditions = fields(parse(conditions_bytes), "format lab_conditions_sha256 cells")
    if (
        conditions["format"] != "release-network-conditions-v1"
        or not isinstance(cells, list)
        or not cells
    ):
        raise Invalid("invalid network conditions")
    if entitlement not in ("none", "private-netns-ipv4-loopback"):
        raise Invalid("invalid network entitlement")
    digest(conditions["lab_conditions_sha256"])
    expected = []
    seen = set()
    for cell in cells:
        try:
            key = (id_(cell["family"]), text(cell["case"]), text(cell["load"]))
        except (KeyError, TypeError) as exc:
            raise Invalid("invalid network cell") from exc
        if key in seen or key[0] not in _NETWORK_FAMILIES:
            raise Invalid("duplicate or unknown network cell")
        seen.add(key)
        mode = "private-netns-ipv4-loopback" if key[0] == "ordinary-tcp" else "none"
        if mode != "none" and entitlement != mode:
            raise Invalid("TCP requires private network scope")
        expected.append(dict(zip(("family", "case", "load", "network"), (*key, mode))))
    if conditions["cells"] != expected:
        raise Invalid("network conditions mismatch")
    return {
        tuple(row[k] for k in ("family", "case", "load")): row["network"]
        for row in expected
    }


def validate(
    *,
    request_bytes,
    manifest_bytes,
    reservation_bytes,
    conditions_bytes,
    cohort_bytes,
    index_bytes,
    plans,
    effective_blocks,
    pins,
    now_ns,
    lab_conditions_bytes
):
    """Validate links only; plans and ordered block digests need independent audit.

    plans and effective_blocks map (family, case, load) to exact plan bytes and
    per-slot ordered digests respectively. pins independently supplies request,
    manifest, reservation, conditions, build receipt, store, phase, revision and tree. Raises Invalid.
    """
    fields(
        pins,
        "request manifest reservation conditions lab_conditions build_receipt store_id phase revision tree",
    )
    for value, name in (
        (request_bytes, "request"),
        (manifest_bytes, "manifest"),
        (reservation_bytes, "reservation"),
        (conditions_bytes, "conditions"),
    ):
        if sha(value) != digest(pins[name]):
            raise Invalid("independent pin mismatch")
    for name in ("revision", "tree"):
        if not isinstance(pins[name], str) or not re.fullmatch(
            r"(?:[0-9a-f]{40}|[0-9a-f]{64})", pins[name]
        ):
            raise Invalid("invalid candidate identity")
    request = fields(
        parse(request_bytes),
        "format phase store_id manifest_sha256 build_receipt_sha256 reservation_sha256 cohort_commitment_sha256 score_plan_sha256 evidence_index_sha256 attempts",
    )
    phase = request["phase"]
    if (
        request["format"] != "release-request-v3"
        or phase not in ("calibration", "held-out")
        or request["evidence_index_sha256"] is not None
    ):
        raise Invalid("invalid pre-capture request")
    id_(request["store_id"])
    if (
        request["build_receipt_sha256"] != digest(pins["build_receipt"])
        or request["store_id"] != id_(pins["store_id"])
        or phase != pins["phase"]
    ):
        raise Invalid("independent trust scope mismatch")
    if (
        request["manifest_sha256"] != pins["manifest"]
        or request["reservation_sha256"] != pins["reservation"]
    ):
        raise Invalid("request pin mismatch")
    manifest = parse(manifest_bytes)
    if (
        not isinstance(manifest, dict)
        or manifest.get("format")
        != (
            "release-calibration-manifest-v3"
            if phase == "calibration"
            else "release-manifest-v3"
        )
        or manifest.get("candidate_revision") != pins["revision"]
        or manifest.get("candidate_tree") != pins["tree"]
        or not isinstance(manifest.get("cells"), list)
        or not manifest["cells"]
    ):
        raise Invalid("manifest candidate or phase mismatch")
    reservation = fields(
        parse(reservation_bytes),
        "format id candidate_revision candidate_tree manifest_sha256 host_id cgroup_id cpus memory_max_bytes memory_swap_max_bytes scratch_max_bytes network not_before_ns expires_ns conditions_sha256",
    )
    if (
        reservation["format"] != "release-reservation-v3"
        or reservation["candidate_revision"] != pins["revision"]
        or reservation["candidate_tree"] != pins["tree"]
        or reservation["manifest_sha256"] != pins["manifest"]
        or reservation["conditions_sha256"] != pins["conditions"]
    ):
        raise Invalid("reservation binding mismatch")
    for key in ("id", "host_id", "cgroup_id"):
        id_(reservation[key])
    cpus = reservation["cpus"]
    if (
        not isinstance(cpus, list)
        or not cpus
        or any(type(x) is not int or x < 0 for x in cpus)
        or cpus != sorted(set(cpus))
    ):
        raise Invalid("invalid CPU scope")
    for key in (
        "memory_max_bytes",
        "memory_swap_max_bytes",
        "scratch_max_bytes",
        "not_before_ns",
        "expires_ns",
    ):
        natural(reservation[key])
    natural(now_ns)
    if not reservation["not_before_ns"] <= now_ns < reservation[
        "expires_ns"
    ] or reservation["network"] not in ("none", "private-netns-ipv4-loopback"):
        raise Invalid("invalid reservation interval or network")
    validate_network_conditions(
        conditions_bytes, manifest["cells"], reservation["network"]
    )
    if (
        type(lab_conditions_bytes) is not bytes
        or sha(lab_conditions_bytes) != digest(pins["lab_conditions"])
        or parse(conditions_bytes)["lab_conditions_sha256"] != pins["lab_conditions"]
    ):
        raise Invalid("independent lab conditions mismatch")
    cohort = fields(parse(cohort_bytes), "format phase cohort_id attempts")
    if (
        sha(cohort_bytes) != digest(request["cohort_commitment_sha256"])
        or cohort["format"] != "release-cohort-v3"
        or cohort["phase"] != phase
        or canonical(cohort["attempts"]) != canonical(request["attempts"])
    ):
        raise Invalid("cohort mismatch")
    id_(cohort["cohort_id"])
    index = parse(index_bytes)
    if (
        index_bytes != canonical(index)
        or sha(index_bytes) != digest(request["score_plan_sha256"])
        or not isinstance(index, list)
    ):
        raise Invalid("invalid score plan index")
    expected_index, expected_attempts, seen_cells, seen_blocks = [], [], set(), set()
    for cell in manifest["cells"]:
        if not isinstance(cell, dict):
            raise Invalid("invalid cell")
        try:
            key = (id_(cell["family"]), text(cell["case"]), text(cell["load"]))
            plan_hash = digest(cell["score_plan_sha256"])
            if key in seen_cells or sha(plans[key]) != plan_hash:
                raise Invalid("duplicate cell or plan mismatch")
            seen_cells.add(key)
            expected_index.append(
                dict(zip(("family", "case", "load", "sha256"), (*key, plan_hash)))
            )
            plan = parse(plans[key])
            if plan.get("format") != "paired-score-plan-v1":
                raise Invalid("invalid plan format")
            slots = plan["primary"] + plan["reserve"]
            if len({slot["id"] for slot in slots}) != len(slots):
                raise Invalid("duplicate slot")
            if not isinstance(plan["primary"], list) or not isinstance(
                plan["reserve"], list
            ):
                raise Invalid("invalid slots")
            for slot in slots:
                descriptor = slot["arm_descriptor"]
                slot_id = id_(slot["id"])
                order = slot["order"]
                if (
                    order not in ("fixed-first", "candidate-first")
                    or descriptor["order"] != order
                    or sha(canonical(descriptor)) != digest(slot["ledger_sha256"])
                ):
                    raise Invalid("invalid descriptor or order")
                blocks = effective_blocks[key][slot_id]
                if not isinstance(blocks, list) or not blocks:
                    raise Invalid("missing effective blocks")
                for block in blocks:
                    digest(block)
                    if block in seen_blocks:
                        raise Invalid("effective block reused across attempts")
                seen_blocks.update(blocks)
                aggregate = sha(b"".join(bytes.fromhex(b) for b in sorted(blocks)))
                if aggregate != digest(descriptor["effective_work_sha256"]):
                    raise Invalid("effective-work mismatch")
                arms = (
                    ["fixed", "candidate"]
                    if order == "fixed-first"
                    else ["candidate", "fixed"]
                )
                expected_attempts.append(
                    dict(
                        zip(
                            (
                                "family",
                                "case",
                                "load",
                                "slot_id",
                                "order",
                                "descriptor_sha256",
                                "effective_block_sha256",
                                "arms",
                            ),
                            (*key, slot_id, order, slot["ledger_sha256"], blocks, arms),
                        )
                    )
                )
            if set(effective_blocks[key]) != {slot["id"] for slot in slots}:
                raise Invalid("extra or missing effective blocks")
        except (KeyError, TypeError) as exc:
            raise Invalid("missing or malformed plan binding") from exc
    if (
        any(key[0] == "ordinary-tcp" for key in seen_cells)
        and reservation["network"] != "private-netns-ipv4-loopback"
    ):
        raise Invalid("TCP requires private network scope")
    if (
        set(plans) != seen_cells
        or set(effective_blocks) != seen_cells
        or index != expected_index
        or request["attempts"] != expected_attempts
    ):
        raise Invalid("attempts or index mismatch")
