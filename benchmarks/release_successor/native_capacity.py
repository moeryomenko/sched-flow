"""Opt-in necessary capacity gate for authenticated synthetic native plans.

The caller authenticates the native plans, frozen plan pins and trusted scorer.
This gate proves no observed counts, custody, qualification or eligibility.
"""

import hashlib
import re

import metric_registry
import native_geometry

# Pressure populations and scalar SMT lack a proved frozen-to-successor class
# bridge. They remain unsupported even if their generic counts appear large.
FIXTURES = {
    "scan": "scan",
    "chase": "chase",
    "mixed-ts-ves": "mixed",
    "file": "file",
    "ordinary-tcp": "tcp",
    "cancel": "cancel",
}
MAX_FROZEN_PLAN_BYTES = 16 * 1024 * 1024
MAX_TOTAL_FROZEN_PLAN_BYTES = 64 * 1024 * 1024


def validate(
    plans,
    *,
    scorer,
    frozen_plan_bytes,
    frozen_plan_pins,
    max_plan_bytes,
    max_total_plan_bytes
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
                != FIXTURES[key[0]]
                or type(frozen.get("classes")) is not list
                or set(frozen["classes"]) != set(plan["geometry"]["offers_per_block"])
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
