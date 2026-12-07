"""Bounded synthetic chunked-plan proof; not signed acceptance or authority.

The caller independently authenticates exact root pins, adapters, projectors,
geometry and scratch limits. This module never opens captures or proves actual
execution, custody, phases, qualification, or an operational plan. Proof bytes
are not accepted by the existing signed resolver or frozen release interface.
"""

import hashlib
import json

import native_block_input
import native_geometry
import native_index_store
import request
import scoring


def _decode(raw):
    try:
        return json.loads(
            raw,
            object_pairs_hook=native_block_input._object,
            parse_constant=native_block_input._nonfinite,
        )
    except (UnicodeError, json.JSONDecodeError, RecursionError) as error:
        raise ValueError("invalid chunked plan JSON") from error


def _validate_root(root, limits):
    if (
        type(root) is not dict
        or set(root)
        != {
            "format",
            "phase",
            "cell",
            "geometry",
            "classes",
            "objective",
            "controls",
            "slots",
        }
        or root["format"] != "successor-synthetic-chunked-plan-v1"
        or root["phase"] not in ("calibration", "held-out")
        or type(root["cell"]) is not list
        or len(root["cell"]) != 3
        or any(type(x) is not str or not x for x in root["cell"])
        or type(root["objective"]) is not str
        or not root["objective"]
        or type(root["controls"]) is not dict
    ):
        raise ValueError("invalid chunked plan root")
    g = root["geometry"]
    if (
        type(limits) is not dict
        or set(limits) != set(native_geometry._LIMITS)
        or any(not native_geometry._positive(v) for v in limits.values())
        or type(g) is not dict
        or set(g) != set(native_geometry._GEOMETRY)
        or any(
            not native_geometry._positive(g[k])
            for k in native_geometry._GEOMETRY
            if k not in ("offers_per_block", "placement")
        )
        or type(g["offers_per_block"]) is not dict
        or not g["offers_per_block"]
        or any(
            type(k) is not str or not k or not native_geometry._positive(v)
            for k, v in g["offers_per_block"].items()
        )
        or type(g["placement"]) is not list
        or not g["placement"]
        or any(type(x) is not int or x < 0 for x in g["placement"])
        or len(set(g["placement"])) != len(g["placement"])
        or type(root["classes"]) is not list
        or root["classes"] != sorted(g["offers_per_block"])
    ):
        raise ValueError("invalid chunked plan geometry")
    count = 6 if root["phase"] == "calibration" else 18
    if type(root["slots"]) is not list or len(root["slots"]) != count:
        raise ValueError("invalid chunked plan slot count")
    costs = dict(
        blocks=count * g["blocks"],
        offers=count * g["blocks"] * sum(g["offers_per_block"].values()),
        duration_ns=count
        * g["blocks"]
        * sum(
            g[k] for k in ("warmup_ns", "measurement_ns", "drain_ns", "quiescence_ns")
        ),
        file_bytes=count * g["blocks"] * g["file_bytes"],
        record_bytes=count * g["blocks"] * g["record_bytes"],
        memory_bytes=g["memory_bytes"],
        scratch_bytes=g["scratch_bytes"],
    )
    if any(costs[k] > limits[k] for k in costs):
        raise ValueError("chunked plan geometry exceeds independent limits")
    ids = set()
    for i, slot in enumerate(root["slots"]):
        if (
            type(slot) is not dict
            or set(slot) != {"id", "coordinate", "order", "chunks"}
            or type(slot["id"]) is not str
            or not slot["id"]
            or slot["id"] in ids
            or type(slot["coordinate"]) is not int
            or slot["coordinate"] != i
            or slot["order"] != ("fixed-first" if i % 2 == 0 else "candidate-first")
            or type(slot["chunks"]) is not list
            or not slot["chunks"]
        ):
            raise ValueError("invalid chunked plan slot")
        ids.add(slot["id"])


def prove(
    directory_fd,
    roots,
    expected_identities,
    expected_pins,
    geometry_limits,
    bounds,
    *,
    scratch,
    project,
):
    """Return canonical proof bytes after complete bounded synthetic preflight.

    roots is an ordered list of root bytes matched to independently supplied
    ordered (phase,family,case,load) identities, SHA-256 pins and geometry limits.
    project(root, block) is independently trusted, must validate every effective
    input and require each block to match the committed root controls, and must
    not mutate root. Same-slot effective repetitions
    are permitted as in native_geometry; reuse across all other slots, cells and
    phases fails. Hashes in returned proof commit to ordered projections only;
    each is SHA-256 of the fixed ASCII domain "successor-plan-sequence-v1\0"
    followed by concatenated 32-byte binary effective digests in order. They are not existing JSON-list digests,
    signatures or authorization. SQLite pages are bounded by scratch;
    root bytes, one decoded chunk, trusted projector state and Python/OS memory
    are outside that page limit. No process memory bound is claimed.
    """
    if (
        type(roots) is not list
        or not roots
        or type(expected_pins) is not dict
        or type(geometry_limits) is not dict
        or not callable(project)
        or type(expected_identities) is not list
        or len(expected_identities) != len(roots)
        or any(
            type(key) is not tuple
            or len(key) != 4
            or any(type(x) is not str or not x for x in key)
            for key in expected_identities
        )
        or len(set(expected_identities)) != len(expected_identities)
        or type(bounds) is not dict
        or set(bounds)
        != {"root_bytes", "chunk_bytes", "total_bytes", "max_chunks", "max_records"}
        or any(type(v) is not int or v <= 0 for v in bounds.values())
    ):
        raise ValueError("invalid chunked plan proof inputs")
    identities, parsed, total = set(), [], 0
    for raw, key in zip(roots, expected_identities, strict=True):
        if type(raw) is not bytes or not 0 < len(raw) <= bounds["root_bytes"]:
            raise ValueError("chunked plan root byte bound")
        total += len(raw)
        if total > bounds["total_bytes"]:
            raise ValueError("chunked plan byte budget")
        if key not in expected_pins or key not in geometry_limits:
            raise ValueError("chunked plan coverage mismatch")
        pin = expected_pins[key]
        if (
            not native_block_input._digest(pin)
            or hashlib.sha256(raw).hexdigest() != pin
        ):
            raise ValueError("chunked plan root pin mismatch")
        root = _decode(raw)
        if (
            type(root) is not dict
            or type(root.get("cell")) is not list
            or (root.get("phase"), *root["cell"]) != key
        ):
            raise ValueError("invalid chunked plan identity")
        try:
            _validate_root(root, geometry_limits[key])
        except (KeyError, TypeError) as error:
            raise ValueError("invalid chunked plan identity") from error
        identities.add(key)
        parsed.append((key, pin, root))
    if identities != set(expected_pins) or identities != set(geometry_limits):
        raise ValueError("chunked plan coverage mismatch")
    chunks = records = 0
    chunk_paths = set()
    summaries = []
    with native_index_store.open_store(scratch) as store:
        for root_number, (key, pin, root) in enumerate(parsed):
            slots = []
            for slot in root["slots"]:
                position = 0
                ordered = hashlib.sha256(b"successor-plan-sequence-v1\0")
                owner = (root_number, slot["coordinate"])
                for spec in slot["chunks"]:
                    if (
                        type(spec) is not dict
                        or set(spec) != {"start", "count", "path", "sha256"}
                        or type(spec["start"]) is not int
                        or spec["start"] != position
                        or type(spec["count"]) is not int
                        or spec["count"] <= 0
                        or spec["count"] > root["geometry"]["blocks"] - position
                        or not native_block_input._digest(spec["sha256"])
                    ):
                        raise ValueError("invalid plan chunk range")
                    path = native_block_input._path(spec["path"])
                    if path in chunk_paths:
                        raise ValueError("plan chunk path reused")
                    chunk_paths.add(path)
                    chunks += 1
                    records += spec["count"]
                    if chunks > bounds["max_chunks"] or records > bounds["max_records"]:
                        raise ValueError("chunked plan count budget")
                    raw = scoring.read_capture_snapshot(
                        directory_fd,
                        path,
                        spec["sha256"],
                        min(bounds["chunk_bytes"], bounds["total_bytes"] - total),
                    )
                    total += len(raw)
                    chunk = _decode(raw)
                    if (
                        type(chunk) is not dict
                        or set(chunk)
                        != {
                            "format",
                            "phase",
                            "cell",
                            "slot",
                            "coordinate",
                            "start",
                            "blocks",
                        }
                        or chunk["format"] != "successor-synthetic-plan-chunk-v1"
                        or chunk["phase"] != root["phase"]
                        or chunk["cell"] != root["cell"]
                        or chunk["slot"] != slot["id"]
                        or type(chunk["coordinate"]) is not int
                        or chunk["coordinate"] != slot["coordinate"]
                        or type(chunk["start"]) is not int
                        or chunk["start"] != position
                        or type(chunk["blocks"]) is not list
                        or len(chunk["blocks"]) != spec["count"]
                    ):
                        raise ValueError("plan chunk identity or coverage mismatch")
                    for block in chunk["blocks"]:
                        digest = native_geometry._digest(project(root, block))
                        store.add_block(
                            owner,
                            dict(
                                ordinal=position,
                                path=f"{root_number}/{slot['coordinate']}/{position}",
                                sha256=digest,
                            ),
                            False,
                        )
                        ordered.update(bytes.fromhex(digest))
                        position += 1
                    del chunk, raw
                if position != root["geometry"]["blocks"]:
                    raise ValueError("plan chunk coverage mismatch")
                slots.append(
                    dict(
                        id=slot["id"],
                        coordinate=slot["coordinate"],
                        order=slot["order"],
                        blocks=position,
                        effective_sequence_sha256=ordered.hexdigest(),
                    )
                )
            summaries.append(
                dict(phase=key[0], cell=list(key[1:]), root_sha256=pin, slots=slots)
            )
    return request.canonical(
        dict(format="successor-synthetic-plan-proof-v1", roots=summaries)
    )
