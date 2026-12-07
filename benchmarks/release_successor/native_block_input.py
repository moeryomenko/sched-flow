"""Pinned file-backed input staging for diagnostic successor native matrices.

The caller authenticates the directory, plans, expected identities, arm-index
pins and all bounds. This module does not establish authority or custody.
"""

import copy
import json
import re

import native_geometry
import native_index_store
import native_tcp_binding
import native_file_cancel_binding
import scoring

ARMS = ("fixed", "candidate")


def _object(pairs):
    value = {}
    for key, item in pairs:
        if key in value:
            raise ValueError("duplicate index member")
        value[key] = item
    return value


def _nonfinite(_):
    raise ValueError("nonfinite index value")


def _path(value):
    if (
        type(value) is not str
        or not value
        or value.startswith("/")
        or "\\" in value
        or "\0" in value
        or any(part in ("", ".", "..") for part in value.split("/"))
    ):
        raise ValueError("invalid relative path")
    return value


def _digest(value):
    return type(value) is str and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def load(
    directory_fd,
    expected,
    cells,
    arm_pins,
    limits,
    bounds,
    *,
    distinct_blocks=False,
    scan_ledger=None,
    cpu_adapter=None,
    tcp_adapter=None,
    file_adapter=None,
    cancel_pressure=None,
    stream_sink=None,
    chunked_limits=None,
    disk_scratch=None,
):
    """Load synthetic blocks, optionally using private page-bounded scratch.

    Disk mode requires chunked_limits and a streaming sink. Scratch bounds only
    SQLite database pages; input plans, root chunk tables, one decoded chunk,
    Python/SQLite caches and OS memory remain separately resident.
    """
    args = (directory_fd, expected, cells, arm_pins, limits, bounds)
    opts = dict(
        distinct_blocks=distinct_blocks,
        scan_ledger=scan_ledger,
        cpu_adapter=cpu_adapter,
        tcp_adapter=tcp_adapter,
        file_adapter=file_adapter,
        cancel_pressure=cancel_pressure,
        stream_sink=stream_sink,
        chunked_limits=chunked_limits,
    )
    if disk_scratch is None:
        return _load(*args, **opts)
    if chunked_limits is None or stream_sink is None:
        raise ValueError("disk index requires chunked streaming")
    with native_index_store.open_store(disk_scratch) as store:
        return _load(*args, **opts, disk_store=store)


def _load(
    directory_fd,
    expected,
    cells,
    arm_pins,
    limits,
    bounds,
    *,
    distinct_blocks=False,
    scan_ledger=None,
    cpu_adapter=None,
    tcp_adapter=None,
    file_adapter=None,
    cancel_pressure=None,
    stream_sink=None,
    chunked_limits=None,
    disk_store=None,
):
    """Load pinned arm indexes and their ordered immutable block snapshots.

    cells is an ordered list of {plan, indexes}. Each indexes entry repeats a
    slot's id, coordinate and order and maps each arm to its relative index
    path. arm_pins maps (phase, family, case, load, slot-id, arm) to the
    independently authenticated SHA-256 of that exact index file. bounds has
    index_bytes, block_bytes and total_bytes; total includes indexes and blocks,
    counting every read including allowed repetitions. All index metadata is
    validated before the first block read. With distinct_blocks, every block
    locator and digest must be unique; the default permits repetition within
    an arm. Returned ordered pin and capture lists match the existing
    native_matrix cell input shape.
    An optional trusted stream_sink(metadata, bytes) receives one verified
    payload at a time after every index has passed. It must return None,
    release payload references before returning to maintain one-block payload
    residency, and keep effects rollback-safe and results unpublished until
    this call returns successfully. A failure propagates without a completion
    result; already delivered callbacks cannot be undone by this loader.
    V2 opt-in chunked_limits requires positive chunk_bytes, max_chunks,
    max_records and max_metadata_bytes across the entire call. Each signed
    root carries ordered {start,count,path,sha256} chunk commitments. Each
    chunk contains format, start and blocks with absolute ordinals. Chunk
    reads also obey index_bytes and total_bytes. All roots and chunks are
    validated before any block read. Metadata remains resident in memory,
    bounded by the supplied record and chunk counts and serialized metadata
    byte limit. Decoded Python overhead is not equal to serialized bytes;
    uniqueness remains in memory and plans remain unchunked. This is not a
    disk-spooled or full-process memory bound. This is diagnostic
    transport only.
    Scan plans require an independently trusted scan_ledger validator. The
    caller authenticates ledger pins before calling this transport loader.
    CPU and TCP plans require their trusted adapters and prior ledger pin checks.
    Caller must authenticate these arguments, check arm authorization and use
    the exact intended directory; an index digest or path grants no authority.
    """
    # V2 is opt-in. All limits apply across all roots and chunks in this call.
    if chunked_limits is not None and (
        type(chunked_limits) is not dict
        or set(chunked_limits)
        != {"chunk_bytes", "max_chunks", "max_records", "max_metadata_bytes"}
        or any(type(v) is not int or v <= 0 for v in chunked_limits.values())
    ):
        raise ValueError("invalid chunked index limits")
    if stream_sink is not None and not callable(stream_sink):
        raise ValueError("invalid trusted stream sink")
    if type(distinct_blocks) is not bool:
        raise ValueError("invalid distinct block policy")
    expected, cells, arm_pins, limits, bounds, chunked_limits = copy.deepcopy(
        (expected, cells, arm_pins, limits, bounds, chunked_limits)
    )
    if (
        type(expected) is not list
        or not expected
        or type(cells) is not list
        or len(expected) != len(cells)
        or type(arm_pins) is not dict
    ):
        raise ValueError("matrix coverage mismatch")
    if (
        type(bounds) is not dict
        or set(bounds) != {"index_bytes", "block_bytes", "total_bytes"}
        or any(type(value) is not int or value <= 0 for value in bounds.values())
    ):
        raise ValueError("invalid snapshot bounds")
    plans = []
    for identity, cell in zip(expected, cells):
        if (
            type(identity) is not dict
            or set(identity) != {"phase", "cell"}
            or type(identity["phase"]) is not str
            or type(identity["cell"]) is not list
            or type(cell) is not dict
            or set(cell) != {"plan", "indexes"}
            or type(cell["plan"]) is not dict
            or identity["phase"] != cell["plan"].get("phase")
            or identity["cell"] != cell["plan"].get("cell")
        ):
            raise ValueError("matrix identity mismatch")
        native_file_cancel_binding.family(
            cell["plan"],
            scan_ledger,
            cpu_adapter,
            tcp_adapter,
            file_adapter,
            cancel_pressure,
        )
        plans.append(cell["plan"])
    native_file_cancel_binding.validate_work(
        plans, scan_ledger, cpu_adapter, tcp_adapter, file_adapter, cancel_pressure
    )
    native_geometry.validate_matrix(
        plans,
        limits,
        lambda plan, block: native_file_cancel_binding.project(
            plan,
            block,
            scan_ledger,
            cpu_adapter,
            tcp_adapter,
            file_adapter,
            cancel_pressure,
        ),
    )
    requests, used, index_paths = [], set(), set()
    for cell in cells:
        plan = cell["plan"]
        indexes = cell["indexes"]
        if type(indexes) is not list or len(indexes) != len(plan["slots"]):
            raise ValueError("index slot coverage mismatch")
        for slot, entry in zip(plan["slots"], indexes):
            if (
                type(entry) is not dict
                or set(entry) != {"id", "coordinate", "order", "arms"}
                or any(
                    type(entry[k]) is not type(slot[k]) or entry[k] != slot[k]
                    for k in ("id", "coordinate", "order")
                )
                or type(entry["arms"]) is not dict
                or set(entry["arms"]) != set(ARMS)
            ):
                raise ValueError("index slot identity mismatch")
            for arm in ARMS:
                identity = (plan["phase"], *plan["cell"], slot["id"], arm)
                path = _path(entry["arms"][arm])
                pin = arm_pins.get(identity)
                if identity in used or path in index_paths or not _digest(pin):
                    raise ValueError("invalid or duplicate arm index pin")
                used.add(identity)
                index_paths.add(path)
                requests.append((plan, slot, arm, path, pin, identity))
    if used != set(arm_pins):
        raise ValueError("arm index pin coverage mismatch")
    remaining = bounds["total_bytes"]
    indexes, owners, digests = {}, {}, {}
    chunk_paths, chunk_digests = set(), set()
    metadata_bytes = chunk_count = record_count = 0

    def accept_block(block, ordinal, identity):
        if (
            type(block) is not dict
            or set(block) != {"ordinal", "path", "sha256"}
            or type(block["ordinal"]) is not int
            or block["ordinal"] != ordinal
            or not _digest(block["sha256"])
        ):
            raise ValueError("invalid block pin")
        name = _path(block["path"])
        if name in index_paths:
            raise ValueError("block path reused")
        if disk_store is not None:
            disk_store.add_block(identity, block, distinct_blocks)
            return
        if name in owners and (
            distinct_blocks or owners[name] != (identity, block["sha256"])
        ):
            raise ValueError("block path reused")
        if block["sha256"] in digests and (
            distinct_blocks or digests[block["sha256"]] != identity
        ):
            raise ValueError("block digest reused")
        owners[name] = (identity, block["sha256"])
        digests[block["sha256"]] = identity

    for plan, slot, arm, path, pin, identity in requests:
        raw = scoring.read_capture_snapshot(
            directory_fd,
            path,
            pin,
            min(
                bounds["index_bytes"],
                remaining,
                (
                    chunked_limits["max_metadata_bytes"] - metadata_bytes
                    if chunked_limits is not None
                    else remaining
                ),
            ),
        )
        remaining -= len(raw)
        metadata_bytes += len(raw)
        if (
            chunked_limits is not None
            and metadata_bytes > chunked_limits["max_metadata_bytes"]
        ):
            raise ValueError("index metadata budget exceeded")
        try:
            value = json.loads(
                raw, object_pairs_hook=_object, parse_constant=_nonfinite
            )
        except (UnicodeError, json.JSONDecodeError, RecursionError) as error:
            raise ValueError("invalid arm index JSON") from error
        scope = {"format", "phase", "cell", "slot", "coordinate", "order", "arm"}
        if (
            type(value) is not dict
            or value.get("phase") != plan["phase"]
            or value.get("cell") != plan["cell"]
            or value.get("slot") != slot["id"]
            or type(value.get("coordinate")) is not int
            or value["coordinate"] != slot["coordinate"]
            or value.get("order") != slot["order"]
            or value.get("arm") != arm
        ):
            raise ValueError("arm index scope or coverage mismatch")
        if value.get("format") == "successor-native-arm-block-index-v1":
            if set(value) != scope | {"blocks"} or type(value["blocks"]) is not list:
                raise ValueError("arm index scope or coverage mismatch")
            blocks = value["blocks"]
        elif (
            value.get("format") == "successor-native-arm-block-index-v2"
            and chunked_limits is not None
        ):
            if (
                set(value) != scope | {"chunks"}
                or type(value["chunks"]) is not list
                or not value["chunks"]
            ):
                raise ValueError("invalid chunked index root")
            blocks = []
            next_ordinal = 0
            for chunk in value["chunks"]:
                if (
                    type(chunk) is not dict
                    or set(chunk) != {"start", "count", "path", "sha256"}
                    or type(chunk["start"]) is not int
                    or chunk["start"] != next_ordinal
                    or type(chunk["count"]) is not int
                    or chunk["count"] <= 0
                    or chunk["count"] > len(slot["blocks"]) - next_ordinal
                    or not _digest(chunk["sha256"])
                ):
                    raise ValueError("invalid chunk range or pin")
                chunk_count += 1
                record_count += chunk["count"]
                name = _path(chunk["path"])
                if (
                    chunk_count > chunked_limits["max_chunks"]
                    or record_count > chunked_limits["max_records"]
                    or name in index_paths
                    or (disk_store is None and name in chunk_paths)
                    or (disk_store is None and chunk["sha256"] in chunk_digests)
                ):
                    raise ValueError("chunk count, records or identity exceeds bound")
                if disk_store is None:
                    chunk_paths.add(name)
                    chunk_digests.add(chunk["sha256"])
                else:
                    disk_store.add_chunk(name, chunk["sha256"])
                raw_chunk = scoring.read_capture_snapshot(
                    directory_fd,
                    name,
                    chunk["sha256"],
                    min(
                        chunked_limits["chunk_bytes"],
                        bounds["index_bytes"],
                        remaining,
                        chunked_limits["max_metadata_bytes"] - metadata_bytes,
                    ),
                )
                remaining -= len(raw_chunk)
                metadata_bytes += len(raw_chunk)
                if metadata_bytes > chunked_limits["max_metadata_bytes"]:
                    raise ValueError("index metadata budget exceeded")
                try:
                    decoded = json.loads(
                        raw_chunk, object_pairs_hook=_object, parse_constant=_nonfinite
                    )
                except (UnicodeError, json.JSONDecodeError, RecursionError) as error:
                    raise ValueError("invalid index chunk JSON") from error
                if (
                    type(decoded) is not dict
                    or set(decoded) != {"format", "start", "blocks"}
                    or decoded["format"] != "successor-native-arm-block-chunk-v1"
                    or type(decoded["start"]) is not int
                    or decoded["start"] != chunk["start"]
                    or type(decoded["blocks"]) is not list
                    or len(decoded["blocks"]) != chunk["count"]
                ):
                    raise ValueError("index chunk scope or coverage mismatch")
                if disk_store is None:
                    blocks.extend(decoded["blocks"])
                else:
                    for block in decoded["blocks"]:
                        accept_block(block, next_ordinal, identity)
                        next_ordinal += 1
                if disk_store is None:
                    next_ordinal += chunk["count"]
                del decoded, raw_chunk
            if next_ordinal != len(slot["blocks"]):
                raise ValueError("arm index scope or coverage mismatch")
        else:
            raise ValueError("unsupported arm index format")
        if (
            disk_store is None
            or value["format"] == "successor-native-arm-block-index-v1"
        ) and len(blocks) != len(slot["blocks"]):
            raise ValueError("arm index scope or coverage mismatch")
        if (
            chunked_limits is not None
            and value["format"] == "successor-native-arm-block-index-v1"
        ):
            record_count += len(blocks)
            if record_count > chunked_limits["max_records"]:
                raise ValueError("index record budget exceeded")
        if (
            disk_store is None
            or value["format"] == "successor-native-arm-block-index-v1"
        ):
            for ordinal, block in enumerate(blocks):
                accept_block(block, ordinal, identity)
        if disk_store is None:
            indexes[identity] = blocks
    if disk_store is None and chunk_paths.intersection(owners):
        raise ValueError("chunk path reused as block path")
    output = []
    block_count = 0
    for cell in cells:
        plan = cell["plan"]
        pins, captures = [], []
        for slot in plan["slots"]:
            pin_arms, capture_arms = {}, {}
            for arm in ARMS:
                identity = (plan["phase"], *plan["cell"], slot["id"], arm)
                pin_arms[arm], capture_arms[arm] = [], []
                for block in (
                    indexes[identity]
                    if disk_store is None
                    else disk_store.blocks(identity)
                ):
                    data = scoring.read_capture_snapshot(
                        directory_fd,
                        block["path"],
                        block["sha256"],
                        min(
                            bounds["block_bytes"],
                            plan["geometry"]["file_bytes"],
                            plan["geometry"]["record_bytes"],
                            remaining,
                        ),
                    )
                    remaining -= len(data)
                    if stream_sink is None:
                        pin_arms[arm].append(block["sha256"])
                        capture_arms[arm].append(data)
                    else:
                        metadata = dict(
                            phase=plan["phase"],
                            cell=tuple(plan["cell"]),
                            slot_id=slot["id"],
                            coordinate=slot["coordinate"],
                            order=slot["order"],
                            arm=arm,
                            ordinal=block["ordinal"],
                            sha256=block["sha256"],
                        )
                        if stream_sink(metadata, data) is not None:
                            raise ValueError("stream sink must return None")
                        block_count += 1
                        del data
            identity = {key: slot[key] for key in ("id", "coordinate", "order")}
            pins.append(dict(identity, arms=pin_arms))
            captures.append(dict(identity, arms=capture_arms))
        if stream_sink is None:
            output.append({"pins": pins, "captures": captures})
    if stream_sink is not None:
        return {
            "format": "successor-native-stream-v1",
            "blocks": block_count,
            "total_bytes": bounds["total_bytes"] - remaining,
        }
    return {
        "format": "successor-native-block-snapshots-v1",
        "cells": output,
        "total_bytes": bounds["total_bytes"] - remaining,
    }
