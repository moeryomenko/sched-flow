"""Synthetic-only signed metadata binding for successor-native diagnostics.

This is not RoleResolver orchestration, original-request authorization, real
custody, a replay result, or qualification. Legacy v3 evidence retains its
raw-stream hash semantics; this separate format binds arm index hashes.
"""

import authority
import evidence_acceptance
import native_geometry
import native_scan_binding
import native_cpu_binding
import native_tcp_binding
import native_file_cancel_binding
import request


def validate(
    *,
    acceptance_args,
    expected_cells,
    plan_bytes,
    plan_pins,
    plan_index_bytes,
    descriptor_bytes,
    limits,
    scan_ledger=None,
    scan_ledger_pins=None,
    cpu_adapter=None,
    cpu_ledger_pins=None,
    tcp_adapter=None,
    tcp_ledger_pins=None,
    file_adapter=None,
    cancel_pressure=None,
    io_ledger_pins=None,
    io_bindings=None
):
    """Verify synthetic signatures and bind native metadata to exact plans.

    acceptance_args are the independent arguments of evidence_acceptance.validate,
    excluding descriptor_sha256s. expected_cells is the independently obtained
    ordered list of (family, case, load) tuples. plan_bytes and descriptor_bytes
    follow that order; plan_pins is an independently authenticated role pin map.
    Scan requires an independently trusted scan_ledger validator and ordered
    independently authenticated scan_ledger_pins for every scan cell. CPU
    cells require a trusted CPU adapter and independently pinned ledgers. TCP
    cells require a trusted TCP adapter and independently pinned ledgers.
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
    plans, descriptors, versions = [], [], set()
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
        if type(envelope) is not dict:
            raise ValueError("successor-native score plan required")
        version = envelope.get("format")
        if version == "successor-native-score-plan-v1":
            if set(envelope) != {"format", "plan"} or "native_contract" in cell:
                raise ValueError("mixed native metadata versions")
        elif version == "successor-native-score-plan-v2":
            fields = {"format", "plan", "classes", "objective", "evidence_format"}
            if (
                set(envelope) != fields
                or type(envelope["objective"]) is not str
                or not envelope["objective"]
                or type(envelope["classes"]) is not list
                or not envelope["classes"]
                or any(
                    type(value) is not str or not value for value in envelope["classes"]
                )
                or envelope["classes"] != sorted(set(envelope["classes"]))
                or envelope["evidence_format"] != "successor-native-evidence-v1"
            ):
                raise ValueError("invalid successor-native score plan")
        else:
            raise ValueError("successor-native score plan required")
        versions.add(version)
        plan = envelope["plan"]
        if (
            type(plan) is not dict
            or plan.get("phase") != phase
            or plan.get("cell") != list(key)
        ):
            raise ValueError("native plan identity mismatch")
        if (
            native_file_cancel_binding.family(
                plan,
                scan_ledger,
                cpu_adapter,
                tcp_adapter,
                file_adapter,
                cancel_pressure,
            )
            in ("scan", "cpu", "tcp", "file", "cancel")
            and version != "successor-native-score-plan-v2"
        ):
            raise ValueError("native family requires strict native plan v2")
        if version == "successor-native-score-plan-v2":
            geometry = plan.get("geometry")
            if (
                type(geometry) is not dict
                or type(geometry.get("offers_per_block")) is not dict
                or sorted(geometry["offers_per_block"]) != envelope["classes"]
            ):
                raise ValueError("native class coverage mismatch")
            expected_contract = {
                "format": "successor-native-cell-contract-v1",
                "plan": plan,
                "classes": envelope["classes"],
                "objective": envelope["objective"],
                "evidence_format": envelope["evidence_format"],
            }
            contract = cell.get("native_contract")
            try:
                if request.canonical(contract) != request.canonical(expected_contract):
                    raise ValueError("native manifest contract mismatch")
            except (TypeError, OverflowError) as error:
                raise ValueError("invalid native manifest contract") from error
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
    if len(versions) != 1:
        raise ValueError("mixed native metadata versions")
    native_file_cancel_binding.validate_work(
        plans, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure
    )
    projected = native_geometry.validate_matrix(
        plans,
        limits,
        lambda plan, block: native_file_cancel_binding.project(
            plan,
            block,
            scan_ledger,
            cpu_adapter,
            tcp_adapter,
            file_adapter,
            cancel_pressure,
        ),
    )
    if scan_ledger is not None or scan_ledger_pins is not None:
        native_scan_binding.validate_pins(plans, scan_ledger_pins)
    if cpu_adapter is not None or cpu_ledger_pins is not None:
        native_cpu_binding.validate_pins(plans, cpu_ledger_pins)
    if tcp_adapter is not None or tcp_ledger_pins is not None:
        native_tcp_binding.validate_pins(plans, tcp_ledger_pins)
    if (
        file_adapter is not None
        or cancel_pressure is not None
        or io_ledger_pins is not None
        or io_bindings is not None
    ):
        native_file_cancel_binding.validate_pins_and_controls(
            plans, io_ledger_pins, io_bindings
        )
    signed_attempts, expected_attempts, arm_pins = original.get("attempts"), [], {}
    for key, plan, descriptor, slot_projections in zip(
        expected_cells, plans, descriptors, projected, strict=True
    ):
        attempts = descriptor["attempts"]
        if type(attempts) is not list or len(attempts) != len(plan["slots"]):
            raise ValueError("native attempt coverage mismatch")
        for slot, attempt, blocks in zip(
            plan["slots"], attempts, slot_projections, strict=True
        ):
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
                    effective_block_sha256=list(blocks),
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
