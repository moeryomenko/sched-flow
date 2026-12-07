"""Mixed-family diagnostic replay with matrix-wide pre-decode checks.

The caller authenticates all descriptors, expected identities, policy inputs,
limits, capture pins, and frozen adapter modules. No custody or qualification
is established by this module.
"""

import copy

import native_geometry
import pressure_arm
import smt_arm


def _family(plan):
    if type(plan) is not dict or type(plan.get("cell")) is not list or not plan["cell"]:
        raise ValueError("invalid cell identity")
    family = plan["cell"][0]
    if family == "saturated-smt":
        return "smt"
    if family in ("memory", "shutdown"):
        return "pressure"
    raise ValueError("unsupported native family")


def _project(plan, block):
    return (smt_arm._project if _family(plan) == "smt" else pressure_arm._project)(
        plan, block
    )


def assemble(
    expected, cells, limits, budget, *, pressure, native_blocks, native_policy
):
    """Preflight all cells and pins before dispatching either native decoder.

    expected is the independently authenticated ordered phase/cell list. Each
    cell uses its existing SMT or pressure matrix entry schema. limits applies
    to every plan. budget bounds total bytes and SMT JSONL records; pressure
    captures are single JSON documents bounded by bytes, not JSONL records.
    Caller authenticates each per-cell byte budget and adapter dependencies.
    """
    return _assemble(
        expected,
        cells,
        limits,
        budget,
        {"smt", "pressure"},
        pressure=pressure,
        native_blocks=native_blocks,
        native_policy=native_policy,
    )


def _assemble(
    expected, cells, limits, budget, allowed, *, pressure, native_blocks, native_policy
):
    expected, cells, limits, budget = copy.deepcopy((expected, cells, limits, budget))
    if (
        type(expected) is not list
        or not expected
        or type(cells) is not list
        or len(expected) != len(cells)
    ):
        raise ValueError("matrix coverage mismatch")
    if (
        type(budget) is not dict
        or set(budget) != {"bytes", "smt_records"}
        or any(type(value) is not int or value <= 0 for value in budget.values())
    ):
        raise ValueError("invalid matrix budget")
    plans, families = [], []
    for identity, cell in zip(expected, cells):
        if (
            type(identity) is not dict
            or set(identity) != {"phase", "cell"}
            or type(identity["phase"]) is not str
            or type(identity["cell"]) is not list
            or type(cell) is not dict
            or type(cell.get("plan")) is not dict
        ):
            raise ValueError("invalid matrix cell")
        plan = cell["plan"]
        family = _family(plan)
        if family not in allowed:
            raise ValueError("unsupported native family")
        fields = (
            {"plan", "contrast", "pins", "captures", "budget"}
            if family == "smt"
            else {"plan", "pins", "captures", "budget", "policy_controls"}
        )
        if (
            set(cell) != fields
            or identity["phase"] != plan.get("phase")
            or identity["cell"] != plan.get("cell")
        ):
            raise ValueError("matrix identity mismatch")
        plans.append(plan)
        families.append(family)
    native_geometry.validate_matrix(plans, limits, _project)
    size = records = 0
    seen = set()
    for cell, family in zip(cells, families):
        if family == "smt":
            amount, count, pins = smt_arm._preflight(
                cell["plan"],
                limits,
                cell["contrast"],
                cell["pins"],
                cell["captures"],
                cell["budget"],
            )
            records += count
        else:
            amount, pins = pressure_arm._preflight(
                cell["plan"],
                limits,
                cell["pins"],
                cell["captures"],
                cell["budget"],
                cell["policy_controls"],
            )
        if seen.intersection(pins):
            raise ValueError("capture reused across cells or phases")
        seen.update(pins)
        size += amount
        if size > budget["bytes"] or records > budget["smt_records"]:
            raise ValueError("matrix capture budget exceeded")
    results = []
    for cell, family in zip(cells, families):
        if family == "smt":
            result = smt_arm._replay(
                cell["plan"], cell["contrast"], cell["pins"], cell["captures"]
            )
        else:
            result = pressure_arm._replay(
                cell["plan"],
                cell["pins"],
                cell["captures"],
                cell["policy_controls"],
                pressure=pressure,
                native_blocks=native_blocks,
                native_policy=native_policy,
            )
        results.append(result)
    return {"format": "successor-native-matrix-diagnostic-v1", "cells": results}
