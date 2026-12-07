"""Read-only inspection of synthetic claims; this cannot establish custody."""

import json
import sqlite3
from pathlib import Path

import claims


def inspect_synthetic(
    path, *, store_id, request_sha256, phase, attempts, primary_ordinals, observed
):
    """Compare a validated request and independent capture hashes to one snapshot.

    observed is an ordered list of dictionaries with exactly slot_id, order,
    descriptor_sha256, fixed_sha256 and candidate_sha256, corresponding to
    attempts. None represents an absent capture. Returns identities of only
    never-started reserves. Raises Refused on incomplete or inconsistent state.
    Caller must independently validate and bind all arguments to request bytes,
    plans and observed capture bytes. No result conveys real custody authority.
    """
    claims._digest(request_sha256)
    if (
        phase not in ("calibration", "held-out")
        or not isinstance(attempts, list)
        or not attempts
    ):
        raise claims.Refused("invalid request")
    if (
        not isinstance(primary_ordinals, set)
        or not primary_ordinals
        or any(
            type(n) is not int or n < 0 or n >= len(attempts) for n in primary_ordinals
        )
        or not isinstance(observed, list)
        or len(observed) != len(attempts)
    ):
        raise claims.Refused("invalid independent evidence")
    uri = Path(path).resolve().as_uri() + "?mode=ro"
    try:
        db = sqlite3.connect(uri, uri=True)
        try:
            db.execute("PRAGMA query_only = ON")
            db.execute("BEGIN")
            if db.execute("PRAGMA user_version").fetchone() != (5,) or db.execute(
                "SELECT format, store_id FROM synthetic_store"
            ).fetchall() != [("release-synthetic-store-v1", store_id)]:
                raise claims.Refused("synthetic store identity mismatch")
            if db.execute(
                "SELECT phase FROM claims WHERE request = ?", (request_sha256,)
            ).fetchall() != [(phase,)]:
                raise claims.Refused("request or phase mismatch")
            rows = db.execute(
                "SELECT ordinal, family, case_name, load_name, slot, descriptor, first_arm, is_primary FROM attempts WHERE request = ? ORDER BY ordinal",
                (request_sha256,),
            ).fetchall()
            if len(rows) != len(attempts):
                raise claims.Refused("attempt count mismatch")
            for table in ("blocks", "arms"):
                orphans = db.execute(
                    "SELECT count(*) FROM "
                    + table
                    + " AS item LEFT JOIN attempts AS a "
                    "ON a.request = item.request AND a.ordinal = item.ordinal "
                    "WHERE item.request = ? AND a.request IS NULL",
                    (request_sha256,),
                ).fetchone()
                if orphans != (0,):
                    raise claims.Refused("orphaned synthetic state")
            unused = set()
            intervals = []
            for i, (row, attempt, evidence) in enumerate(zip(rows, attempts, observed)):
                if not isinstance(attempt, dict) or set(attempt) != {
                    "family",
                    "case",
                    "load",
                    "slot_id",
                    "descriptor_sha256",
                    "effective_block_sha256",
                    "arms",
                    "order",
                }:
                    raise claims.Refused("invalid attempt")
                arms = attempt["arms"]
                if (
                    arms not in (["fixed", "candidate"], ["candidate", "fixed"])
                    or attempt["order"] != arms[0] + "-first"
                ):
                    raise claims.Refused("invalid order")
                for key in ("family", "case", "load", "slot_id"):
                    claims._text(attempt[key])
                claims._digest(attempt["descriptor_sha256"])
                blocks = attempt["effective_block_sha256"]
                if not isinstance(blocks, list) or not blocks:
                    raise claims.Refused("invalid blocks")
                for block in blocks:
                    claims._digest(block)
                expected = (
                    i,
                    attempt["family"],
                    attempt["case"],
                    attempt["load"],
                    attempt["slot_id"],
                    attempt["descriptor_sha256"],
                    arms[0],
                    int(i in primary_ordinals),
                )
                if row != expected:
                    raise claims.Refused("frozen attempt mismatch")
                stored_blocks = db.execute(
                    "SELECT position, digest FROM blocks WHERE request = ? AND ordinal = ? ORDER BY position",
                    (request_sha256, i),
                ).fetchall()
                if stored_blocks != list(enumerate(blocks)):
                    raise claims.Refused("frozen blocks mismatch")
                if not isinstance(evidence, dict) or set(evidence) != {
                    "slot_id",
                    "order",
                    "descriptor_sha256",
                    "fixed_sha256",
                    "candidate_sha256",
                }:
                    raise claims.Refused("invalid observed evidence")
                if any(
                    evidence[k] != attempt[k]
                    for k in ("slot_id", "order", "descriptor_sha256")
                ):
                    raise claims.Refused("observed identity mismatch")
                for arm in arms:
                    value = evidence[arm + "_sha256"]
                    if value is not None:
                        claims._digest(value)
                started = db.execute(
                    "SELECT sequence, position, arm, input_commitment, capture_sha256 FROM arms WHERE request = ? AND ordinal = ? ORDER BY position",
                    (request_sha256, i),
                ).fetchall()
                if not started and i not in primary_ordinals:
                    if any(evidence[arm + "_sha256"] is not None for arm in arms):
                        raise claims.Refused("capture for never-started reserve")
                    unused.add(
                        (
                            (attempt["family"], attempt["case"], attempt["load"]),
                            attempt["slot_id"],
                        )
                    )
                    continue
                if i not in primary_ordinals:
                    raise claims.Refused("started reserve is unsupported")
                if len(started) != 2:
                    raise claims.Refused("incomplete or never-started primary")
                commitment = json.dumps(blocks, separators=(",", ":"))
                for position, (sequence, pos, arm, inputs, capture) in enumerate(
                    started
                ):
                    if (
                        type(sequence) is not int
                        or sequence <= 0
                        or pos != position
                        or arm != arms[position]
                        or inputs != commitment
                        or capture is None
                        or capture != evidence[arm + "_sha256"]
                    ):
                        raise claims.Refused("incomplete or mismatched arm")
                    claims._digest(capture)
                if started[0][0] >= started[1][0]:
                    raise claims.Refused("invalid arm sequence")
                intervals.append((started[0][0], started[1][0]))
            intervals.sort()
            if any(
                left[1] >= right[0] for left, right in zip(intervals, intervals[1:])
            ):
                raise claims.Refused("overlapping attempts")
            return frozenset(unused)
        finally:
            db.close()
    except sqlite3.Error as exc:
        raise claims.Refused("unavailable or invalid synthetic store") from exc
