"""Matrix-wide preflight for diagnostic successor scalar SMT replay.

Inputs, expected identities, and limits must be independently authenticated.
No custody, qualification, or independence of varied work is established.
"""

import copy

import native_geometry
import smt_arm


def assemble(expected, cells, limits, budget):
    """Preflight all ordered cells before decoding any of their captures.

    expected is the independently authenticated ordered list of dictionaries
    with phase and cell. Each corresponding cells entry contains plan,
    contrast, pins, captures and a per-cell budget as accepted by smt_arm.
    limits applies to every plan; budget bounds combined raw bytes and records
    across the whole matrix. Same-slot repeated blocks remain permitted.
    """
    expected, cells, limits, budget = (copy.deepcopy(value) for value in
                                       (expected, cells, limits, budget))
    if (type(expected) is not list or not expected or type(cells) is not list or
            len(cells) != len(expected)):
        raise ValueError("matrix coverage mismatch")
    if (type(budget) is not dict or set(budget) != {"bytes", "records"} or
            any(type(value) is not int or value <= 0 for value in budget.values())):
        raise ValueError("invalid matrix budget")
    plans = []
    for identity, cell in zip(expected, cells):
        if (type(identity) is not dict or set(identity) != {"phase", "cell"} or
                type(identity["phase"]) is not str or type(identity["cell"]) is not list or
                type(cell) is not dict or set(cell) != {"plan", "contrast", "pins", "captures", "budget"} or
                type(cell["plan"]) is not dict or
                identity["phase"] != cell["plan"].get("phase") or
                identity["cell"] != cell["plan"].get("cell")):
            raise ValueError("matrix identity mismatch")
        plans.append(cell["plan"])
    native_geometry.validate_matrix(plans, limits, smt_arm._project)
    size = records = 0
    seen = set()
    for cell in cells:
        block_size, block_records, pins = smt_arm._preflight(
            cell["plan"], limits, cell["contrast"], cell["pins"],
            cell["captures"], cell["budget"])
        if seen.intersection(pins):
            raise ValueError("capture reused across cells or phases")
        seen.update(pins)
        size += block_size
        records += block_records
        if size > budget["bytes"] or records > budget["records"]:
            raise ValueError("matrix capture budget exceeded")
    results = [smt_arm._replay(cell["plan"], cell["contrast"], cell["pins"], cell["captures"])
               for cell in cells]
    return {"format": "successor-smt-matrix-diagnostic-v1", "cells": results}
