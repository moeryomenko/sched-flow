"""Opt-in scan/SMT/pressure diagnostic matrix; no release authority."""

import copy

import native_geometry
import native_matrix
import pressure_arm
import scan_arm
import smt_arm


def assemble(
    expected, cells, limits, budget, *, ledger, pressure, native_blocks, native_policy
):
    """Preflight the whole matrix before decoding any capture.

    Scan cells add ledger_pins to the pressure-shaped cell. Every plan,
    ledger pin, capture pin and resource budget is independently authenticated
    by the caller. Frozen adapters and ledger validator are trusted inputs.
    """
    expected, cells, limits, budget = copy.deepcopy((expected, cells, limits, budget))
    if (
        type(expected) is not list
        or not expected
        or type(cells) is not list
        or len(cells) != len(expected)
        or type(budget) is not dict
        or set(budget) != {"bytes", "smt_records"}
        or any(type(n) is not int or n <= 0 for n in budget.values())
    ):
        raise ValueError("invalid scan matrix bounds")
    plans, families = [], []
    for identity, cell in zip(expected, cells, strict=True):
        if (
            type(identity) is not dict
            or set(identity) != {"phase", "cell"}
            or type(cell) is not dict
            or type(cell.get("plan")) is not dict
        ):
            raise ValueError("invalid scan matrix cell")
        plan = cell["plan"]
        if identity["phase"] != plan.get("phase") or identity["cell"] != plan.get(
            "cell"
        ):
            raise ValueError("scan matrix identity mismatch")
        family = (
            "scan"
            if type(plan.get("cell")) is list
            and plan["cell"]
            and plan["cell"][0] == "scan"
            else native_matrix._family(plan)
        )
        fields = (
            {"plan", "contrast", "pins", "captures", "budget"}
            if family == "smt"
            else (
                {"plan", "pins", "captures", "budget", "policy_controls", "ledger_pins"}
                if family == "scan"
                else {"plan", "pins", "captures", "budget", "policy_controls"}
            )
        )
        if set(cell) != fields:
            raise ValueError("scan matrix cell fields mismatch")
        plans.append(plan)
        families.append(family)

    def project(plan, block):
        return (
            scan_arm._project(plan, block, ledger)
            if plan["cell"][0] == "scan"
            else native_matrix._project(plan, block)
        )

    native_geometry.validate_matrix(plans, limits, project)
    size = records = 0
    seen = set()
    for cell, family in zip(cells, families, strict=True):
        if family == "scan":
            amount, pins = scan_arm._preflight(
                cell["plan"],
                limits,
                cell["ledger_pins"],
                cell["pins"],
                cell["captures"],
                cell["budget"],
                cell["policy_controls"],
                ledger,
            )
        elif family == "smt":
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
    for cell, family in zip(cells, families, strict=True):
        if family == "scan":
            result = scan_arm._replay(
                cell["plan"],
                cell["ledger_pins"],
                cell["pins"],
                cell["captures"],
                cell["policy_controls"],
                ledger,
                native_blocks,
            )
        elif family == "smt":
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
    return {"format": "successor-scan-matrix-diagnostic-v1", "cells": results}
