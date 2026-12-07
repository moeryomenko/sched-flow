"""Preflight ordered pressure cells before decoding any capture.

The caller authenticates identities, inputs, limits, pins and frozen modules.
This diagnostic does not establish custody, eligibility or qualification.
"""

import copy

import native_geometry
import pressure_arm


def assemble(expected, cells, limits, budget, *, pressure, native_blocks, native_policy):
    """Audit ordered cells only after all plans and pinned bytes pass preflight.

    expected is the independently authenticated ordered list of phase/cell
    dictionaries. Each cell has plan, pins, captures, budget and policy_controls
    accepted by pressure_arm. budget bounds raw bytes across the whole matrix.
    Repeated blocks within one slot and arm retain their ordered multiplicity.
    """
    expected, cells, limits, budget = copy.deepcopy((expected, cells, limits, budget))
    if (type(expected) is not list or not expected or type(cells) is not list or
            len(cells) != len(expected)):
        raise ValueError("matrix coverage mismatch")
    if type(budget) is not int or budget <= 0:
        raise ValueError("invalid matrix budget")
    plans = []
    for identity, cell in zip(expected, cells):
        if (type(identity) is not dict or set(identity) != {"phase", "cell"} or
                type(identity["phase"]) is not str or type(identity["cell"]) is not list or
                type(cell) is not dict or set(cell) != {"plan", "pins", "captures", "budget", "policy_controls"} or
                type(cell["plan"]) is not dict or
                identity["phase"] != cell["plan"].get("phase") or
                identity["cell"] != cell["plan"].get("cell")):
            raise ValueError("matrix identity mismatch")
        plans.append(cell["plan"])
    native_geometry.validate_matrix(plans, limits, pressure_arm._project)
    size, seen = 0, set()
    for cell in cells:
        block_size, pins = pressure_arm._preflight(cell["plan"], limits, cell["pins"],
            cell["captures"], cell["budget"], cell["policy_controls"])
        if seen.intersection(pins):
            raise ValueError("capture reused across cells or phases")
        seen.update(pins)
        size += block_size
        if size > budget:
            raise ValueError("matrix capture budget exceeded")
    results = [pressure_arm._replay(cell["plan"], cell["pins"], cell["captures"],
               cell["policy_controls"], pressure=pressure, native_blocks=native_blocks,
               native_policy=native_policy) for cell in cells]
    return {"format": "successor-pressure-matrix-diagnostic-v1", "cells": results}
