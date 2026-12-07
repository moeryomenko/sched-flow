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
    for key in (
        "seed",
        "steps",
        "footprint_kib",
        "ves_percent",
        "offered_per_core_per_second",
        "offer_deadline_ns",
        "warmup_ns",
        "measurement_ns",
        "background_mib_per_second",
        "coordinator",
    ):
        if type(controls[key]) is not int or controls[key] < 0:
            raise ValueError("invalid scalar controls")
    if (
        type(controls["background_cpu"]) is not int
        or controls["background_cpu"] < -1
        or type(controls["coordinator_shared"]) is not bool
        or controls["offer_deadline_ns"] != 4_000_000
    ):
        raise ValueError("invalid scalar controls")
    seed, steps = controls["seed"], controls["steps"]
    if (
        type(seed) is not int
        or not 0 <= seed <= MASK32
        or type(steps) is not int
        or not 1 <= steps <= MASK32
    ):
        raise ValueError("invalid scalar payload controls")
    return {
        "format": "successor-smt-scalar-payload-plan-v1",
        "schedule": schedule,
        "controls": {
            key: copy.deepcopy(controls[key])
            for key in sorted(controls)
            if key != "policy"
        },
        "payload": {
            "algorithm": "lcg64-offer-plus-core-seed-v1",
            "seed": seed,
            "steps": steps,
        },
    }


def digest(controls):
    data = json.dumps(
        project(controls),
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=True,
        allow_nan=False,
    ).encode("ascii")
    return hashlib.sha256(data).hexdigest()


def payload(controls, core_index, offer):
    """Calculate one planned input/output using C++ unsigned wraparound."""
    return _payload(project(controls), core_index, offer)


def _payload(plan, core_index, offer):
    if (
        type(core_index) is not int
        or not 0 <= core_index < len(plan["schedule"]["cores"])
        or type(offer) is not int
        or not 1 <= offer <= plan["schedule"]["offers_per_core"]
    ):
        raise ValueError("invalid core or offer")
    seed = (plan["payload"]["seed"] + core_index) & MASK32
    value = step((offer + seed) & MASK64)
    return {"input": value, "output": expected(value, plan["payload"]["steps"])}


def verify(block):
    """Check every accepted payload witness from a direct verified block.

    This checks emitted input/output against the plan; it does not prove
    independent observation, custody, or actual execution of those values.
    """
    bound = smt_schedule.bind(block)
    if (
        type(block.get("scalar_payload_version")) is not int
        or block["scalar_payload_version"] != 1
    ):
        raise ValueError("scalar payload witness version required")
    controls = block["controls"]
    plan = project(controls)
    indices = {
        core["primary"]: index for index, core in enumerate(bound["schedule"]["cores"])
    }
    checked = 0
    for row in block["offers"]:
        if row["type"] != "task":
            continue
        expected_payload = _payload(plan, indices[row["core"]], row["offer"])
        for field in ("input", "output"):
            value = row.get("payload_" + field)
            if type(value) is not int or value != expected_payload[field]:
                raise ValueError("scalar payload witness mismatch")
        checked += 1
    return {
        "format": "successor-smt-scalar-payload-audit-v1",
        "checked": checked,
        "plan_sha256": digest(controls),
        "schedule": bound,
    }


def project_mixed(controls, witness):
    """Validate the independently committed per-core canonical cycle graph."""
    schedule = smt_schedule.project(controls, mixed=True)
    if (
        controls["footprint_kib"] != 16
        or controls["ves_percent"] not in (25, 50, 75)
        or type(witness) is not dict
        or set(witness) != {"format", "cycles"}
        or witness["format"] != "successor-smt-mixed-work-v1"
        or type(witness["cycles"]) is not list
        or len(witness["cycles"]) != len(schedule["cores"])
    ):
        raise ValueError("invalid bounded mixed SMT graph commitment")
    cycles = []
    for placement, entry in zip(schedule["cores"], witness["cycles"], strict=True):
        if (
            type(entry) is not dict
            or set(entry) != {"primary", "cycle"}
            or type(entry["primary"]) is not int
            or entry["primary"] != placement["primary"]
            or type(entry["cycle"]) is not list
            or len(entry["cycle"]) != 4096
            or any(type(v) is not int or not 0 <= v < 4096 for v in entry["cycle"])
            or entry["cycle"][0] != 0
            or len(set(entry["cycle"])) != 4096
        ):
            raise ValueError("invalid canonical mixed SMT cycle")
        cycles.append(copy.deepcopy(entry))
    scalar_controls = dict(controls, workload="scalar-integer")
    scalar = project(scalar_controls)
    scalar["format"] = "successor-smt-mixed-payload-plan-v1"
    scalar["schedule"] = schedule
    scalar["controls"]["workload"] = "mixed"
    scalar["cycles"] = cycles
    return scalar


def verify_mixed(block, witness):
    """Bind actual per-core graphs and every accepted mixed task to the plan."""
    bound = smt_schedule.bind(block)
    if (
        type(block.get("mixed_payload_version")) is not int
        or block["mixed_payload_version"] != 1
    ):
        raise ValueError("mixed payload witness version required")
    plan = project_mixed(block["controls"], witness)
    actual_cycles = block.get("mixed_cycles")
    if (
        type(actual_cycles) is not list
        or len(actual_cycles) != len(plan["cycles"])
        or any(
            type(cycle) is not list
            or len(cycle) != 4096
            or any(type(vertex) is not int for vertex in cycle)
            for cycle in actual_cycles
        )
        or actual_cycles != [entry["cycle"] for entry in plan["cycles"]]
    ):
        raise ValueError("actual mixed graph differs from signed plan")
    indices = {core["primary"]: i for i, core in enumerate(bound["schedule"]["cores"])}
    checked = 0
    for row in block["offers"]:
        if row["type"] != "task":
            continue
        index = indices[row["core"]]
        if row["class"] == "ves":
            expected_payload = {
                "input": 0,
                "output": plan["cycles"][index]["cycle"][
                    block["controls"]["steps"] % 4096
                ],
            }
        elif row["class"] == "ts":
            expected_payload = _payload(plan, index, row["offer"])
        else:
            raise ValueError("invalid mixed task class")
        for field in ("input", "output"):
            value = row.get("payload_" + field)
            if type(value) is not int or value != expected_payload[field]:
                raise ValueError("mixed task payload mismatch")
        checked += 1
    return {
        "format": "successor-smt-mixed-payload-audit-v1",
        "checked": checked,
        "schedule": bound,
    }
