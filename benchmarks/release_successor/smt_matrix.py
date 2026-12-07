"""Matrix-wide preflight for diagnostic successor scalar SMT replay.

Inputs, expected identities, and limits must be independently authenticated.
No custody, qualification, or independence of varied work is established.
"""

import native_matrix


def assemble(expected, cells, limits, budget):
    """Replay only SMT cells after all ordered inputs pass preflight."""
    if (
        type(budget) is not dict
        or set(budget) != {"bytes", "records"}
        or any(type(value) is not int or value <= 0 for value in budget.values())
    ):
        raise ValueError("invalid matrix budget")
    result = native_matrix._assemble(
        expected,
        cells,
        limits,
        {"bytes": budget["bytes"], "smt_records": budget["records"]},
        {"smt"},
        pressure=None,
        native_blocks=None,
        native_policy=None,
    )
    result["format"] = "successor-smt-matrix-diagnostic-v1"
    return result
