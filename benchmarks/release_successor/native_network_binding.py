"""Independent synthetic native index/network binding; not custody authority.

This diagnostic does not authenticate signatures or observations. The caller
must independently authenticate the native_evidence binding, every supplied
pin, observation provenance, reservation and trusted verifier. Existing v3
capture_sha256 always means raw capture bytes; this format uses a separate
arm_index_sha256 and is not accepted by signed network observation resolvers.
"""

import copy
import re

import request


def validate(
    *,
    mode,
    phase,
    cells,
    native_binding,
    plan_bytes,
    plan_pins,
    descriptor_bytes,
    reservation_bytes,
    reservation_pin,
    manifest_bytes,
    manifest_pin,
    request_bytes,
    request_pin,
    conditions_bytes,
    conditions_pin,
    lab_conditions_bytes,
    lab_conditions_pin,
    candidate_revision,
    candidate_tree,
    observations,
    observation_pins,
    bounds,
    trusted_verifier
):
    """Check independently authenticated synthetic snapshots; read no captures.

    native_binding must be the exact result of independently authenticated
    native_evidence.validate on strict v2 plans and the same descriptor bytes.
    observations maps (family,case,load,slot,arm) to immutable typed bytes;
    observation_pins is independently authenticated and has exact coverage.
    trusted_verifier must independently establish observation provenance and
    return observation, capture_scope, boot_id and namespace_id. This function
    cannot establish that the verifier or observations are genuinely trusted.
    """
    if (
        mode != "synthetic"
        or phase not in ("calibration", "held-out")
        or type(cells) is not list
        or not cells
        or any(
            type(c) is not tuple
            or len(c) != 3
            or any(type(x) is not str or not x for x in c)
            for c in cells
        )
        or len(set(cells)) != len(cells)
        or type(native_binding) is not dict
        or set(native_binding) != {"format", "plans", "arm_index_pins"}
        or native_binding["format"] != "successor-native-evidence-binding-v1"
        or type(native_binding["plans"]) is not list
        or len(native_binding["plans"]) != len(cells)
        or type(native_binding["arm_index_pins"]) is not dict
        or type(plan_bytes) is not list
        or len(plan_bytes) != len(cells)
        or type(plan_pins) is not dict
        or set(plan_pins) != set(cells)
        or type(descriptor_bytes) is not list
        or len(descriptor_bytes) != len(cells)
        or type(observations) is not dict
        or type(observation_pins) is not dict
        or not callable(trusted_verifier)
    ):
        raise ValueError("invalid synthetic native network inputs")
    if (
        type(bounds) is not dict
        or set(bounds) != {"max_snapshot_bytes", "max_total_bytes", "max_records"}
        or any(type(v) is not int or v <= 0 for v in bounds.values())
        or len(cells) > bounds["max_records"]
        or len(observations) > bounds["max_records"]
    ):
        raise ValueError("invalid synthetic network byte or record bounds")
    all_bytes = [
        reservation_bytes,
        manifest_bytes,
        request_bytes,
        conditions_bytes,
        lab_conditions_bytes,
        *plan_bytes,
        *descriptor_bytes,
        *observations.values(),
    ]
    if (
        any(
            type(raw) is not bytes or not 0 < len(raw) <= bounds["max_snapshot_bytes"]
            for raw in all_bytes
        )
        or sum(map(len, all_bytes)) > bounds["max_total_bytes"]
    ):
        raise ValueError("synthetic network snapshot byte budget exceeded")
    (
        cells,
        native_binding,
        plan_bytes,
        plan_pins,
        descriptor_bytes,
        observations,
        observation_pins,
    ) = copy.deepcopy(
        (
            cells,
            native_binding,
            plan_bytes,
            plan_pins,
            descriptor_bytes,
            observations,
            observation_pins,
        )
    )
    for value, pin in (
        (reservation_bytes, reservation_pin),
        (manifest_bytes, manifest_pin),
        (request_bytes, request_pin),
        (conditions_bytes, conditions_pin),
        (lab_conditions_bytes, lab_conditions_pin),
    ):
        if type(value) is not bytes or request.sha(value) != request.digest(pin):
            raise ValueError("independent binding pin mismatch")
    for value in (candidate_revision, candidate_tree):
        if (
            type(value) is not str
            or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", value) is None
        ):
            raise ValueError("invalid candidate identity")
    reservation = request.fields(
        request.parse(reservation_bytes),
        "format id candidate_revision candidate_tree manifest_sha256 host_id cgroup_id cpus memory_max_bytes memory_swap_max_bytes scratch_max_bytes network not_before_ns expires_ns conditions_sha256",
    )
    manifest, original = request.parse(manifest_bytes), request.parse(request_bytes)
    conditions = request.parse(conditions_bytes)
    if (
        reservation["format"] != "release-reservation-v3"
        or reservation["candidate_revision"] != candidate_revision
        or reservation["candidate_tree"] != candidate_tree
        or reservation["manifest_sha256"] != manifest_pin
        or reservation["conditions_sha256"] != conditions_pin
        or type(manifest) is not dict
        or type(manifest.get("cells")) is not list
        or len(manifest["cells"]) != len(cells)
        or any(type(cell) is not dict for cell in manifest["cells"])
        or [
            tuple(c.get(k) for k in ("family", "case", "load"))
            for c in manifest["cells"]
            if type(c) is dict
        ]
        != cells
        or type(original) is not dict
        or original.get("phase") != phase
        or original.get("manifest_sha256") != manifest_pin
        or original.get("reservation_sha256") != reservation_pin
        or type(conditions) is not dict
        or conditions.get("lab_conditions_sha256") != lab_conditions_pin
    ):
        raise ValueError("synthetic native network root mismatch")
    modes = request.validate_network_conditions(
        conditions_bytes, manifest["cells"], reservation["network"]
    )
    attempts = original.get("attempts")
    if type(attempts) is not list:
        raise ValueError("missing original attempts")
    expected, ordered, expected_original_order = {}, [], []
    for cell, manifest_cell, plan, raw_plan, raw_descriptor in zip(
        cells,
        manifest["cells"],
        native_binding["plans"],
        plan_bytes,
        descriptor_bytes,
        strict=True,
    ):
        if (
            type(raw_plan) is not bytes
            or request.sha(raw_plan) != request.digest(plan_pins[cell])
            or type(raw_descriptor) is not bytes
        ):
            raise ValueError("native plan pin mismatch")
        envelope, descriptor = request.parse(raw_plan), request.parse(raw_descriptor)
        if (
            type(envelope) is not dict
            or set(envelope)
            != {"format", "plan", "classes", "objective", "evidence_format"}
            or envelope["format"] != "successor-native-score-plan-v2"
            or request.canonical(envelope["plan"]) != request.canonical(plan)
            or envelope["evidence_format"] != "successor-native-evidence-v1"
            or type(plan) is not dict
            or plan.get("phase") != phase
            or plan.get("cell") != list(cell)
            or type(plan.get("slots")) is not list
            or len(plan["slots"]) != (6 if phase == "calibration" else 18)
            or type(plan.get("geometry")) is not dict
            or type(plan["geometry"].get("offers_per_block")) is not dict
            or envelope["classes"] != sorted(plan["geometry"]["offers_per_block"])
            or type(envelope["objective"]) is not str
            or not envelope["objective"]
            or manifest_cell.get("score_plan_sha256") != plan_pins[cell]
            or request.canonical(manifest_cell.get("native_contract"))
            != request.canonical(
                dict(
                    format="successor-native-cell-contract-v1",
                    plan=plan,
                    classes=envelope["classes"],
                    objective=envelope["objective"],
                    evidence_format=envelope["evidence_format"],
                )
            )
            or type(descriptor) is not dict
            or set(descriptor)
            != {
                "format",
                "phase",
                "cell",
                "score_plan_sha256",
                "manifest_sha256",
                "attempts",
            }
            or descriptor["format"] != "successor-native-evidence-v1"
            or descriptor["phase"] != phase
            or descriptor["cell"] != list(cell)
            or descriptor["score_plan_sha256"] != plan_pins[cell]
            or descriptor["manifest_sha256"] != manifest_pin
            or type(descriptor["attempts"]) is not list
            or len(descriptor["attempts"]) != len(plan["slots"])
        ):
            raise ValueError("strict native descriptor mismatch")
        original_slots = [
            x
            for x in attempts
            if type(x) is dict
            and tuple(x.get(k) for k in ("family", "case", "load")) == cell
        ]
        if len(original_slots) != len(plan["slots"]):
            raise ValueError("native signed attempt coverage mismatch")
        for slot, attempt, original_slot in zip(
            plan["slots"], descriptor["attempts"], original_slots, strict=True
        ):
            slot_hash = request.sha(request.canonical(slot))
            if (
                type(slot) is not dict
                or type(attempt) is not dict
                or set(attempt)
                != {
                    "slot_id",
                    "order",
                    "descriptor_sha256",
                    "fixed_index_sha256",
                    "candidate_index_sha256",
                }
                or attempt["slot_id"] != slot.get("id")
                or attempt["order"] != slot.get("order")
                or attempt["descriptor_sha256"] != slot_hash
                or original_slot.get("slot_id") != slot.get("id")
                or original_slot.get("order") != slot.get("order")
                or original_slot.get("descriptor_sha256") != slot_hash
            ):
                raise ValueError("native attempt identity mismatch")
            arms = (
                ["fixed", "candidate"]
                if slot["order"] == "fixed-first"
                else (
                    ["candidate", "fixed"]
                    if slot["order"] == "candidate-first"
                    else None
                )
            )
            if arms is None or original_slot.get("arms") != arms:
                raise ValueError("native signed arm order mismatch")
            expected_original_order.append((*cell, slot["id"]))
            for arm in arms:
                key = (*cell, slot["id"], arm)
                pin = request.digest(attempt[arm + "_index_sha256"])
                if (
                    key in expected
                    or native_binding["arm_index_pins"].get((phase, *key)) != pin
                ):
                    raise ValueError("native arm index pin mismatch")
                expected[key] = pin
                ordered.append(key)
    if [
        tuple(item.get(k) for k in ("family", "case", "load", "slot_id"))
        for item in attempts
        if type(item) is dict
    ] != expected_original_order or len(attempts) != len(expected_original_order):
        raise ValueError("native signed attempt order mismatch")
    if (
        set(native_binding["arm_index_pins"]) != {(phase, *key) for key in expected}
        or set(observations) != set(expected)
        or set(observation_pins) != set(expected)
    ):
        raise ValueError("native network observation coverage mismatch")
    for key in ordered:
        raw = observations[key]
        if type(raw) is not bytes or request.sha(raw) != request.digest(
            observation_pins[key]
        ):
            raise ValueError("native network observation pin mismatch")
    parsed_observations = {}
    for key in ordered:
        cell, slot, arm = key[:3], key[3], key[4]
        raw = observations[key]
        observation = request.fields(
            request.parse(raw),
            "format phase request_sha256 reservation_sha256 family case load slot_id arm arm_index_sha256 candidate_revision candidate_tree network namespace_id isolation_verified unexpected_access loopback_only",
        )
        network = modes[cell]
        if (
            observation["format"] != "successor-synthetic-native-network-observation-v1"
            or tuple(
                observation[k]
                for k in (
                    "phase",
                    "request_sha256",
                    "reservation_sha256",
                    "family",
                    "case",
                    "load",
                    "slot_id",
                    "arm",
                    "arm_index_sha256",
                    "candidate_revision",
                    "candidate_tree",
                    "network",
                )
            )
            != (
                phase,
                request_pin,
                reservation_pin,
                *cell,
                slot,
                arm,
                expected[key],
                candidate_revision,
                candidate_tree,
                network,
            )
            or observation["isolation_verified"] is not True
            or observation["unexpected_access"] is not False
        ):
            raise ValueError("native network observation identity mismatch")
        if network == "private-netns-ipv4-loopback":
            request.id_(observation["namespace_id"])
            if observation["loopback_only"] is not True:
                raise ValueError("native namespace boundary mismatch")
        elif (
            observation["namespace_id"] is not None
            or observation["loopback_only"] is not False
        ):
            raise ValueError("unexpected native namespace")
        parsed_observations[key] = observation
    output, observed_boot = [], None
    for key in ordered:
        cell, slot, arm = key[:3], key[3], key[4]
        raw = observations[key]
        observation = parsed_observations[key]
        network = modes[cell]
        result = trusted_verifier(
            observation_bytes=raw,
            cell=cell,
            slot_id=slot,
            arm=arm,
            request_sha256=request_pin,
            reservation_sha256=reservation_pin,
            phase=phase,
        )
        if (
            type(result) is not dict
            or set(result)
            != {"observation", "capture_scope", "boot_id", "namespace_id"}
            or request.canonical(result["observation"])
            != request.canonical(observation)
        ):
            raise ValueError("trusted verifier refused or substituted observation")
        scope = copy.deepcopy(result["capture_scope"])
        names = {
            "host_id",
            "boot_id",
            "cgroup_id",
            "cpus",
            "memory_max_bytes",
            "memory_swap_max_bytes",
            "scratch_max_bytes",
            "network",
        }
        if type(scope) is not dict or set(scope) != names:
            raise ValueError("invalid verified scope")
        for name in ("host_id", "boot_id", "cgroup_id"):
            request.id_(scope[name])
        cpus = scope["cpus"]
        if (
            type(cpus) is not list
            or not cpus
            or any(type(v) is not int or v < 0 for v in cpus)
            or cpus != sorted(set(cpus))
        ):
            raise ValueError("invalid verified CPUs")
        for name in ("memory_max_bytes", "memory_swap_max_bytes", "scratch_max_bytes"):
            request.natural(scope[name])
        if (
            scope["boot_id"] != result["boot_id"]
            or scope["network"] != network
            or any(
                request.canonical(scope[name]) != request.canonical(reservation[name])
                for name in names - {"boot_id", "network"}
            )
        ):
            raise ValueError("verified scope differs from reservation")
        if observed_boot is None:
            observed_boot = scope["boot_id"]
        elif scope["boot_id"] != observed_boot:
            raise ValueError("inconsistent verified boot identity")
        namespace = result["namespace_id"]
        if network == "private-netns-ipv4-loopback":
            request.id_(namespace)
            if (
                observation["namespace_id"] != namespace
                or observation["loopback_only"] is not True
            ):
                raise ValueError("native namespace boundary mismatch")
        elif (
            namespace is not None
            or observation["namespace_id"] is not None
            or observation["loopback_only"] is not False
        ):
            raise ValueError("unexpected native namespace")
        output.append(
            dict(
                cell=list(cell),
                slot_id=slot,
                arm=arm,
                arm_index_sha256=expected[key],
                observation_sha256=observation_pins[key],
            )
        )
    return request.canonical(
        dict(format="successor-synthetic-native-network-binding-v1", entries=output)
    )
