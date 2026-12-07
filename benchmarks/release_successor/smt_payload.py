"""Scalar SMT payload projection; no claim that a process executed it.

This is a development prerequisite, not a capture witness or independence key.
In particular seed-only changes do not establish independent effective work.
"""

import copy
import hashlib
import json

import smt_schedule

MASK64 = (1 << 64) - 1
MASK32 = (1 << 32) - 1
FACTOR = 6364136223846793005
INCREMENT = 1442695040888963407


def step(value):
    """The runner's unsigned 64-bit scalar recurrence."""
    if type(value) is not int or not 0 <= value <= MASK64:
        raise ValueError("invalid scalar input")
    return (FACTOR * value + INCREMENT) & MASK64


def expected(value, steps):
    """Apply the recurrence in logarithmic time, as the runner's verifier does."""
    if type(value) is not int or not 0 <= value <= MASK64:
        raise ValueError("invalid scalar input")
    if type(steps) is not int or not 0 <= steps <= MASK32:
        raise ValueError("invalid scalar step count")
    factor, increment = FACTOR, INCREMENT
    while steps:
        if steps & 1:
            value = (factor * value + increment) & MASK64
        increment = increment * (factor + 1) & MASK64
        factor = factor * factor & MASK64
        steps >>= 1
    return value


def project(controls):
    """Return canonical planned schedule and payload controls for fixed scalar.

    Policy is the permitted contrast and is omitted. All other committed
    controls are retained. The projection is not a measurement or custody
    attestation and cannot independently establish effective variation.
    """
    schedule = smt_schedule.project(controls)
    for key in ("seed", "steps", "footprint_kib", "ves_percent",
                "offered_per_core_per_second", "offer_deadline_ns", "warmup_ns",
                "measurement_ns", "background_mib_per_second", "coordinator"):
        if type(controls[key]) is not int or controls[key] < 0:
            raise ValueError("invalid scalar controls")
    if (type(controls["background_cpu"]) is not int or
            controls["background_cpu"] < -1 or
            type(controls["coordinator_shared"]) is not bool or
            controls["offer_deadline_ns"] != 4_000_000):
        raise ValueError("invalid scalar controls")
    seed, steps = controls["seed"], controls["steps"]
    if (type(seed) is not int or not 0 <= seed <= MASK32 or
            type(steps) is not int or not 1 <= steps <= MASK32):
        raise ValueError("invalid scalar payload controls")
    return {"format": "successor-smt-scalar-payload-plan-v1",
            "schedule": schedule,
            "controls": {key: copy.deepcopy(controls[key]) for key in sorted(controls) if key != "policy"},
            "payload": {"algorithm": "lcg64-offer-plus-core-seed-v1",
                        "seed": seed, "steps": steps}}


def digest(controls):
    data = json.dumps(project(controls), sort_keys=True, separators=(",", ":"),
                      ensure_ascii=True, allow_nan=False).encode("ascii")
    return hashlib.sha256(data).hexdigest()


def payload(controls, core_index, offer):
    """Calculate one planned input/output using C++ unsigned wraparound."""
    plan = project(controls)
    if (type(core_index) is not int or not 0 <= core_index < len(plan["schedule"]["cores"]) or
            type(offer) is not int or not 1 <= offer <= plan["schedule"]["offers_per_core"]):
        raise ValueError("invalid core or offer")
    seed = (plan["payload"]["seed"] + core_index) & MASK32
    value = step((offer + seed) & MASK64)
    return {"input": value, "output": expected(value, plan["payload"]["steps"])}
