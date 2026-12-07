"""Preflight ordered pressure cells before decoding any capture.

The caller authenticates identities, inputs, limits, pins and frozen modules.
This diagnostic does not establish custody, eligibility or qualification.
"""

import native_matrix


def assemble(
    expected, cells, limits, budget, *, pressure, native_blocks, native_policy
):
    """Replay only pressure cells after all ordered inputs pass preflight."""
    if type(budget) is not int or budget <= 0:
        raise ValueError("invalid matrix budget")
    result = native_matrix._assemble(
        expected,
        cells,
        limits,
        {"bytes": budget, "smt_records": 1},
        {"pressure"},
        pressure=pressure,
        native_blocks=native_blocks,
        native_policy=native_policy,
    )
    result["format"] = "successor-pressure-matrix-diagnostic-v1"
    return result
