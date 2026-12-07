"""Compose authorized offline ledger binding and matrix independence checks."""

import ledger_binding
import scoring


def check_matrix_ledger_independence(
    expected_cells,
    plans,
    snapshots,
    replay_reports,
    observations,
    unused_reserves,
    *,
    frozen
):
    """Return diagnostics for independently authenticated, already captured inputs.

    Plans must be independently pinned and validated native plans; snapshots must
    be exact authorized coherent ordered ledger records for every planned slot.
    Reports must be actual frozen replay output, and observations must be
    independently authenticated per-block custody records. The unused reserve
    set must be independently authenticated; synthetic custody outputs never
    establish that authentication. Call only after capture authorization, never
    during commitment-only pre-capture readiness. This function opens no inputs,
    establishes neither custody authenticity nor eligibility, and runs no workload.
    """
    if (
        not isinstance(expected_cells, list)
        or not expected_cells
        or any(
            not isinstance(c, tuple)
            or len(c) != 3
            or any(not isinstance(v, str) or not v for v in c)
            for c in expected_cells
        )
        or len(set(expected_cells)) != len(expected_cells)
    ):
        raise ValueError("invalid independent cell coverage")
    if any(
        not isinstance(m, dict) or set(m) != set(expected_cells)
        for m in (plans, snapshots, replay_reports, observations)
    ):
        raise ValueError("cell input coverage mismatch")
    if not isinstance(unused_reserves, (set, frozenset)):
        raise ValueError("invalid unused reserves")
    unused = set(unused_reserves)
    attempts, expected = [], []
    for cell in expected_cells:
        try:
            plan, report = plans[cell], replay_reports[cell]
            if (
                not isinstance(plan, dict)
                or plan.get("adapter") != "native-blocks"
                or (plan.get("case"), plan.get("load")) != cell[1:]
                or not isinstance(report, dict)
                or report.get("adapter") != "native-blocks"
                or (report.get("case"), report.get("load")) != cell[1:]
                or not isinstance(observations[cell], dict)
            ):
                raise ValueError("invalid plan or replay identity")
            bound = ledger_binding.bind_plan(plan, snapshots[cell], frozen=frozen)
            observed_ids = set()
            for section in ("primary", "reserve"):
                slots, pairs = plan[section], report[section]
                if (
                    not isinstance(slots, list)
                    or not isinstance(pairs, list)
                    or len(slots) != len(pairs)
                ):
                    raise ValueError("replay slot coverage mismatch")
                for slot, pair in zip(slots, pairs, strict=True):
                    slot_id = slot["id"]
                    key = (cell, slot_id)
                    expected.append((cell, slot_id, section))
                    if not isinstance(pair, dict) or any(
                        not scoring._same(pair.get(name), slot[name])
                        for name in (
                            "id",
                            "order",
                            "seed",
                            "ledger_sha256",
                            "arm_descriptor",
                        )
                    ):
                        raise ValueError("replay slot or descriptor mismatch")
                    if key in unused and (
                        pair.get("arms") != {}
                        or pair.get("status") != "missing"
                        or pair.get("sources")
                        or pair.get("ledger_path")
                    ):
                        raise ValueError("unused reserve contains replayed arms")
                    if key not in unused:
                        if slot_id not in observations[cell]:
                            raise ValueError("missing custody observations")
                        observed_ids.add(slot_id)
                        attempts.append(
                            (
                                cell,
                                slot_id,
                                pair,
                                bound[slot_id],
                                observations[cell][slot_id],
                            )
                        )
            if set(observations[cell]) != observed_ids:
                raise ValueError("custody observation coverage mismatch")
        except (KeyError, TypeError, IndexError) as error:
            raise ValueError("malformed matrix ledger inputs") from error
    return scoring.check_matrix_independence(attempts, expected, unused)
