"""Synthetic-only signed metadata binding for successor-native diagnostics.

This is not RoleResolver orchestration, original-request authorization, real
custody, a replay result, or qualification. Legacy v3 evidence retains its
raw-stream hash semantics; this separate format binds arm index hashes.
"""

import authority
import evidence_acceptance
import native_geometry
import native_matrix
import request


def validate(
    *,
    acceptance_args,
    expected_cells,
    plan_bytes,
    plan_pins,
    plan_index_bytes,
    descriptor_bytes,
    limits
):
    """Verify synthetic signatures and bind native metadata to exact plans.

    acceptance_args are the independent arguments of evidence_acceptance.validate,
    excluding descriptor_sha256s. expected_cells is the independently obtained
    ordered list of (family, case, load) tuples. plan_bytes and descriptor_bytes
    follow that order; plan_pins is an independently authenticated role pin map.
    Caller independently validates original-request authorization, scope and
    custody; this synthetic-only method grants no authority for real reads.
    """
    if (
        type(acceptance_args) is not dict
        or acceptance_args.get("expected_mode") != "synthetic"
    ):
        raise ValueError("synthetic metadata only")
    if "descriptor_sha256s" in acceptance_args:
        raise ValueError("descriptor pins are derived from supplied bytes")
    if (
        type(expected_cells) is not list
        or not expected_cells
        or any(
            type(cell) is not tuple
            or len(cell) != 3
            or any(type(x) is not str or not x for x in cell)
            for cell in expected_cells
        )
        or len(set(expected_cells)) != len(expected_cells)
        or type(plan_bytes) is not list
        or type(descriptor_bytes) is not list
        or len(plan_bytes) != len(expected_cells)
        or len(descriptor_bytes) != len(expected_cells)
        or any(type(x) is not bytes for x in plan_bytes + descriptor_bytes)
        or type(plan_index_bytes) is not bytes
        or type(plan_pins) is not dict
        or set(plan_pins) != set(expected_cells)
    ):
        raise ValueError("native metadata coverage mismatch")
    descriptor_pins = [authority._sha(raw) for raw in descriptor_bytes]
    evidence_acceptance.validate(**acceptance_args, descriptor_sha256s=descriptor_pins)
    phase = acceptance_args["expected_phase"]
    manifest_raw = acceptance_args["phase_manifest_bytes"]
    manifest = authority._parse(manifest_raw)
    original = authority._parse(acceptance_args["original_request_bytes"])
    if type(manifest) is not dict:
        raise ValueError("invalid manifest")
    cells = manifest.get("cells")
    if (
        type(cells) is not list
        or len(cells) != len(expected_cells)
        or any(type(cell) is not dict for cell in cells)
        or [tuple(c.get(k) for k in ("family", "case", "load")) for c in cells]
        != expected_cells
    ):
        raise ValueError("manifest cell coverage mismatch")
    index = request.parse(plan_index_bytes)
    expected_index = [
        dict(family=key[0], case=key[1], load=key[2], sha256=plan_pins[key])
        for key in expected_cells
    ]
    if (
        request.canonical(index) != plan_index_bytes
        or index != expected_index
        or original.get("score_plan_sha256") != request.sha(plan_index_bytes)
    ):
        raise ValueError("signed score-plan index mismatch")
    plans, descriptors = [], []
    for key, cell, raw_plan, raw_descriptor in zip(
        expected_cells, cells, plan_bytes, descriptor_bytes
    ):
        pin = plan_pins[key]
        if (
            type(pin) is not str
            or cell.get("score_plan_sha256") != pin
            or authority._sha(raw_plan) != pin
        ):
            raise ValueError("independent score-plan pin mismatch")
        envelope = authority._parse(raw_plan)
        if (
            type(envelope) is not dict
            or set(envelope) != {"format", "plan"}
            or envelope["format"] != "successor-native-score-plan-v1"
        ):
            raise ValueError("successor-native score plan required")
        plan = envelope["plan"]
        if (
            type(plan) is not dict
            or plan.get("phase") != phase
            or plan.get("cell") != list(key)
        ):
            raise ValueError("native plan identity mismatch")
        native_matrix._family(plan)
        descriptor = authority._parse(raw_descriptor)
        fields = {
            "format",
            "phase",
            "cell",
            "score_plan_sha256",
            "manifest_sha256",
            "attempts",
        }
        if (
            type(descriptor) is not dict
            or set(descriptor) != fields
            or descriptor["format"] != "successor-native-evidence-v1"
            or descriptor["phase"] != phase
            or descriptor["cell"] != list(key)
            or descriptor["score_plan_sha256"] != pin
            or descriptor["manifest_sha256"] != authority._sha(manifest_raw)
        ):
            raise ValueError("native evidence identity mismatch")
        plans.append(plan)
        descriptors.append(descriptor)
    native_geometry.validate_matrix(plans, limits, native_matrix._project)
    signed_attempts, expected_attempts, arm_pins = original.get("attempts"), [], {}
    for key, plan, descriptor in zip(expected_cells, plans, descriptors):
        attempts = descriptor["attempts"]
        if type(attempts) is not list or len(attempts) != len(plan["slots"]):
            raise ValueError("native attempt coverage mismatch")
        for slot, attempt in zip(plan["slots"], attempts):
            fields = {
                "slot_id",
                "order",
                "descriptor_sha256",
                "fixed_index_sha256",
                "candidate_index_sha256",
            }
            slot_hash = request.sha(request.canonical(slot))
            if (
                type(attempt) is not dict
                or set(attempt) != fields
                or attempt["slot_id"] != slot["id"]
                or attempt["order"] != slot["order"]
                or attempt["descriptor_sha256"] != slot_hash
            ):
                raise ValueError("native attempt descriptor mismatch")
            blocks = [
                native_geometry._digest(native_matrix._project(plan, block))
                for block in slot["blocks"]
            ]
            arms = (
                ["fixed", "candidate"]
                if slot["order"] == "fixed-first"
                else ["candidate", "fixed"]
            )
            expected_attempts.append(
                dict(
                    family=key[0],
                    case=key[1],
                    load=key[2],
                    slot_id=slot["id"],
                    order=slot["order"],
                    descriptor_sha256=slot_hash,
                    effective_block_sha256=blocks,
                    arms=arms,
                )
            )
            for arm in ("fixed", "candidate"):
                pin = attempt[arm + "_index_sha256"]
                request.digest(pin)
                arm_pins[(phase, *key, slot["id"], arm)] = pin
    if signed_attempts != expected_attempts:
        raise ValueError("signed native attempt sequence mismatch")
    return {
        "format": "successor-native-evidence-binding-v1",
        "plans": plans,
        "arm_index_pins": arm_pins,
    }
