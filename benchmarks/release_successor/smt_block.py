"""Bounded development SMT block replay; caller authenticates the commitments.

This adapter does not provide custody, population floors, or qualification.
"""

import hashlib
import json
from pathlib import Path
import re
import sys

# Reuse the runner's development audit, not a second interpretation of events.
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "cpu-workloads"))
from saturated_audit import audit  # noqa: E402

MAX_BYTES = 64 * 1024 * 1024
MAX_RECORDS = 1_000_100
SCOPE = "development-open-loop-saturation-v1"
FIELDS = {
    "scope",
    "policy",
    "workload",
    "seed",
    "footprint_kib",
    "steps",
    "ves_percent",
    "offered_per_core_per_second",
    "offer_deadline_ns",
    "warmup_ns",
    "measurement_ns",
    "background_mib_per_second",
    "background_cpu",
    "coordinator",
    "coordinator_shared",
    "cores",
}
TRIAL_FIELDS = FIELDS - {"scope", "warmup_ns", "measurement_ns", "cores"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, "duplicate JSON key")
        result[key] = value
    return result


def verified_block(raw, expected_sha256, committed, approved_policies):
    """Audit immutable raw bytes against caller-authenticated inputs.

    ``committed`` specifies exact effective controls and ordered CPU placements;
    ``approved_policies`` is supplied independently by the caller. The digest
    and controls must be authenticated outside this function. Returned offers
    retain exact event fields in committed core and offer order. The existing
    audit validates their lifecycle, schedule, class, placement, and drain.
    """
    require(
        type(raw) is bytes and 0 < len(raw) <= MAX_BYTES, "invalid block byte length"
    )
    require(
        type(expected_sha256) is str
        and re.fullmatch(r"[0-9a-f]{64}", expected_sha256) is not None,
        "invalid block digest",
    )
    require(hashlib.sha256(raw).hexdigest() == expected_sha256, "block digest mismatch")
    require(
        type(committed) is dict and set(committed) == FIELDS,
        "invalid committed controls",
    )
    require(committed["scope"] == SCOPE, "explicit saturation scope required")
    require(
        type(approved_policies) in (tuple, list, set, frozenset)
        and bool(approved_policies)
        and all(type(p) is str for p in approved_policies),
        "approved policies required",
    )
    require(
        type(committed["policy"]) is str and committed["policy"] in approved_policies,
        "policy not approved",
    )
    require(type(committed["workload"]) is str, "invalid workload")
    require(type(committed["coordinator_shared"]) is bool, "invalid coordinator mode")
    for key in FIELDS - {"scope", "policy", "workload", "coordinator_shared", "cores"}:
        require(
            type(committed[key]) is int
            and committed[key] >= (-1 if key == "background_cpu" else 0),
            f"invalid committed {key}",
        )
    require(
        committed["offer_deadline_ns"] == 4_000_000
        and committed["offered_per_core_per_second"] > 0
        and committed["measurement_ns"] > 0,
        "invalid successor geometry",
    )
    placements = committed["cores"]
    require(
        type(placements) is list and len(placements) in (1, 2, 4, 7, 8),
        "invalid committed placements",
    )
    for placement in placements:
        require(
            type(placement) is dict
            and set(placement) == {"primary", "peer", "auxiliary_cpu"}
            and all(type(v) is int and v >= 0 for v in placement.values()),
            "invalid committed placement",
        )
    require(raw.endswith(b"\n"), "incomplete JSONL block")
    lines = raw.splitlines()
    require(0 < len(lines) <= MAX_RECORDS, "block record limit exceeded")
    try:
        rows = [
            json.loads(
                line,
                object_pairs_hook=unique_object,
                parse_constant=lambda _: (_ for _ in ()).throw(
                    ValueError("nonfinite JSON")
                ),
            )
            for line in lines
        ]
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError) as error:
        raise ValueError("invalid JSONL block") from error
    require(all(type(row) is dict for row in rows), "invalid JSONL record")
    trial = rows[0]
    require(
        trial.get("mode") == "open-loop"
        and type(trial.get("open_loop_version")) is int
        and trial["open_loop_version"] == 1,
        "successor open-loop block required",
    )
    for key in TRIAL_FIELDS:
        require(
            type(trial.get(key)) is type(committed[key])
            and trial[key] == committed[key],
            f"committed {key} mismatch",
        )
    require(
        type(trial.get("origin_ns")) is int
        and type(trial.get("start_ns")) is int
        and type(trial.get("end_ns")) is int
        and trial["start_ns"] - trial["origin_ns"] == committed["warmup_ns"]
        and trial["end_ns"] - trial["start_ns"] == committed["measurement_ns"],
        "committed phase geometry mismatch",
    )
    actual_placements = [
        {key: row.get(key) for key in ("primary", "peer", "auxiliary_cpu")}
        for row in rows
        if row.get("type") == "core"
    ]
    require(
        actual_placements == placements
        and all(
            type(actual[key]) is int for actual in actual_placements for key in actual
        ),
        "committed placement mismatch",
    )
    core_rows = [row for row in rows if row.get("type") == "core"]
    require(
        all(
            type(row.get("footprint_bytes")) is int and row["footprint_bytes"] >= 0
            for row in core_rows
        ),
        "invalid core footprint",
    )
    requested = committed["footprint_kib"]
    lines = requested * 16
    expected = [
        64
        * (
            lines
            if requested in (16, 512)
            else lines // len(placements) + (index < lines % len(placements))
        )
        for index in range(len(placements))
    ]
    require(
        [row["footprint_bytes"] for row in core_rows] == expected,
        "committed footprint mismatch",
    )
    report = audit(rows)
    order = {placement["primary"]: index for index, placement in enumerate(placements)}
    offers = [row for row in rows if row.get("type") in ("task", "offer_drop")]
    offers.sort(key=lambda row: (order[row["core"]], row["offer"]))
    mixed = trial.get("mixed_payload_version")
    if mixed is not None:
        require(
            type(mixed) is int and mixed == 1 and committed["workload"] == "mixed",
            "invalid mixed payload witness version",
        )
    return {
        **(
            {
                "thread_link": {
                    key: trial.get(key)
                    for key in ("thread_link_version", "thread_clock", "thread_pid")
                }
            }
            if "thread_link_version" in trial
            else {}
        ),
        **(
            {
                "mixed_payload_version": mixed,
                "mixed_cycles": [row.get("mixed_cycle") for row in core_rows],
            }
            if mixed is not None
            else {}
        ),
        "format": "successor-smt-block-v1",
        "scope": SCOPE,
        "raw_sha256": expected_sha256,
        "controls": committed,
        "measurement_window_ns": (trial["start_ns"], trial["end_ns"]),
        "scalar_payload_version": trial.get("scalar_payload_version"),
        "audit": report,
        "offers": offers,
    }
