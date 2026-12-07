"""Opt-in necessary capacity gate for authenticated synthetic native plans.

The caller authenticates the native plans, frozen plan pins and trusted scorer.
This gate proves no observed counts, custody, qualification or eligibility.
"""

import hashlib
import re

import metric_registry
import native_geometry
import pressure_arm

# Scalar SMT lacks a proved frozen-to-successor class bridge.
FIXTURES = {
    "scan": "scan",
    "chase": "chase",
    "mixed-ts-ves": "mixed",
    "file": "file",
    "ordinary-tcp": "tcp",
    "cancel": "cancel",
    "memory": "memory",
    "shutdown": "shutdown",
}
MAX_FROZEN_PLAN_BYTES = 16 * 1024 * 1024
MAX_TOTAL_FROZEN_PLAN_BYTES = 64 * 1024 * 1024


# These are frozen native-blocks populations, not input-supplied labels.
PRESSURE_CLASSES = {
    "memory": {"fill/demand", "replace/demand", "replace/return", "release/return"},
    "shutdown": {"open/work", "overlap/work", "sealed/work"},
}


def _pressure_slot_maxima(plan, slot):
    """Return optimistic maxima from each authenticated ordered input trace."""
    family = plan["cell"][0]
    blocks = slot["blocks"]
    if (
        type(blocks) is not list
        or len(blocks) != plan["geometry"]["blocks"]
        or not blocks
    ):
        raise ValueError("pressure slot block coverage mismatch")
    maxima = dict.fromkeys(PRESSURE_CLASSES[family], 0)
    for block in blocks:
        pressure_arm._project(plan, block)
        offers = block["trace"]["offers"]
        if family == "memory":
            for ordinal, offer in enumerate(offers):
                phase = (
                    "fill" if ordinal < 8 else "replace" if ordinal < 12 else "release"
                )
                population = f"{phase}/{offer['kind']}"
                if population not in maxima:
                    raise ValueError("unsupported memory population")
                maxima[population] += 1
        elif family == "shutdown":
            # Runtime seal phase cannot be inferred from scheduled time.
            for population in maxima:
                maxima[population] += len(offers)
        else:
            raise ValueError("unsupported pressure family")
    return maxima


def _validate_pressure_capacity(plan, requirements):
    if type(requirements) is not list or not requirements:
        raise ValueError("missing applicable population requirements")
    slots = plan["slots"]
    if type(slots) is not list or not slots:
        raise ValueError("missing pressure slots")
    for slot in slots:
        maxima = _pressure_slot_maxima(plan, slot)
        for rule in requirements:
            scope, population, metric, floor = (
                rule[key] for key in ("scope", "population", "metric", "minimum_count")
            )
            if type(floor) is not int or floor < 0:
                raise ValueError("invalid applicable population requirement")
            if scope == "class" and population in maxima:
                upper = maxima[population]
            elif (scope, population) in (
                ("run", "@run"),
                ("lifecycle-v1", "@lifecycle"),
            ):
                upper = len(slot["blocks"])
            else:
                raise ValueError("unknown applicable population scope")
            if upper < floor:
                raise ValueError(
                    f"population cannot reach floor: {scope}/{population}/{metric}"
                )


def validate(
    plans,
    *,
    scorer,
    frozen_plan_bytes,
    frozen_plan_pins,
    max_plan_bytes,
    max_total_plan_bytes,
):
    """Derive registry floors from pinned frozen plans and check each arm.

    plans must be exact v2 plans already authenticated and geometry-validated
    by native_evidence. Frozen plans and their pins are independently supplied;
    scorer is independently trusted frozen code. The returned status is only a
    necessary scheduled-count bound, never an observation or release verdict.
    """
    if (
        type(plans) is not list
        or not plans
        or type(frozen_plan_bytes) is not dict
        or type(frozen_plan_pins) is not dict
        or type(max_plan_bytes) is not int
        or not 0 < max_plan_bytes <= MAX_FROZEN_PLAN_BYTES
        or type(max_total_plan_bytes) is not int
        or not 0 < max_total_plan_bytes <= MAX_TOTAL_FROZEN_PLAN_BYTES
        or not callable(getattr(scorer, "decode_json", None))
        or not callable(getattr(scorer, "validate_plan", None))
    ):
        raise ValueError("invalid independent capacity inputs")
    try:
        keys = [tuple(plan["cell"]) for plan in plans]
        if (
            len(set(keys)) != len(keys)
            or set(frozen_plan_bytes) != set(keys)
            or set(frozen_plan_pins) != set(keys)
        ):
            raise ValueError("frozen capacity plan coverage mismatch")
        total, result = 0, []
        for plan, key in zip(plans, keys, strict=True):
            if key[0] not in FIXTURES:
                raise ValueError("unsupported native population mapping")
            raw, pin = frozen_plan_bytes[key], frozen_plan_pins[key]
            if (
                type(raw) is not bytes
                or not 0 < len(raw) <= max_plan_bytes
                or type(pin) is not str
                or re.fullmatch(r"[0-9a-f]{64}", pin) is None
                or hashlib.sha256(raw).hexdigest() != pin
            ):
                raise ValueError("frozen capacity plan pin or bound mismatch")
            total += len(raw)
            if total > max_total_plan_bytes:
                raise ValueError("frozen capacity plan total exceeds bound")
            frozen = scorer.decode_json(raw)
            scorer.validate_plan(frozen)
            if (
                type(frozen) is not dict
                or frozen.get("adapter") != "native-blocks"
                or frozen.get("case") != key[1]
                or frozen.get("load") != key[2]
                or frozen["primary"][0]["arm_descriptor"]["geometry"]["fixture"]
                != (
                    "affine-chase"
                    if key[0] == "chase" and key[1].startswith("affine-chase/")
                    else FIXTURES[key[0]]
                )
                or type(frozen.get("classes")) is not list
                or set(frozen["classes"])
                != (
                    PRESSURE_CLASSES[key[0]]
                    if key[0] in PRESSURE_CLASSES
                    else set(plan["geometry"]["offers_per_block"])
                )
            ):
                raise ValueError(
                    "frozen capacity plan cell, fixture or classes mismatch"
                )
            phase = plan.get("phase")
            counts = {"calibration": (6, 0), "held-out": (16, 2)}
            if (
                phase not in counts
                or (len(frozen["primary"]), len(frozen["reserve"])) != counts[phase]
            ):
                raise ValueError("frozen capacity plan phase mismatch")
            entries = metric_registry.derive(scorer, frozen)
            if key[0] in PRESSURE_CLASSES:
                _validate_pressure_capacity(plan, entries)
            else:
                native_geometry.validate_population_capacity(plan, entries)
            result.append(
                dict(
                    cell=list(key),
                    frozen_plan_sha256=pin,
                    requirement_count=len(entries),
                )
            )
        return dict(format="successor-native-capacity-necessary-v1", cells=result)
    except (AttributeError, KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed independent capacity input") from error
