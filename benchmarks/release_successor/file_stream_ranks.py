"""Pinned signed synthetic FILE offer-to-completion rank diagnostic.

This scope is diagnostic only: signed synthetic inputs do not establish
custody, lab authority, or release qualification.
"""

import copy
import hashlib
import json
import struct
import tempfile

import exact_ranks
import file_arm
import file_input_witness
import native_file_cancel_binding
from pressure_replay import _nonfinite, _object

MAX_PLAN_BYTES = 128 * 1024 * 1024


def inspect(
    resolver,
    resolver_args,
    plan_bytes,
    *,
    slot_id,
    arm,
    native_blocks,
    scratch_dir,
    max_samples,
    max_scratch_bytes,
    max_working_bytes,
    max_plan_bytes,
    max_total_blocks,
):
    """Resolve every block, then return one complete selected scope's ranks.

    Capture/index budgets are enforced by the resolver. Two simultaneous
    private spools require at most 16 bytes per selected observation, excluding
    selector bookkeeping and filesystem metadata. Plan metadata is resident.
    """
    if (
        type(resolver_args) is not dict
        or "stream_sink" in resolver_args
        or type(plan_bytes) is not bytes
        or type(max_plan_bytes) is not int
        or not 0 < len(plan_bytes) <= max_plan_bytes <= MAX_PLAN_BYTES
        or type(slot_id) is not str
        or not slot_id
        or len(slot_id) > 128
        or type(arm) is not str
        or arm not in file_arm.ARMS
        or type(max_total_blocks) is not int
        or max_total_blocks <= 0
        or scratch_dir is None
        or type(max_samples) is not int
        or not 0 <= max_samples <= exact_ranks.MAX_INT64
        or type(max_scratch_bytes) is not int
        or not 0 <= max_scratch_bytes <= exact_ranks.MAX_INT64
        or type(max_working_bytes) is not int
        or max_working_bytes < exact_ranks.MIN_WORKING_BYTES
    ):
        raise ValueError("invalid FILE rank scope or bounds")
    candidate_cells = resolver_args.get("expected_cells")
    candidate_ledgers = resolver_args.get("io_ledger_pins")
    if (
        type(candidate_cells) is not list
        or len(candidate_cells) != 1
        or type(candidate_cells[0]) is not tuple
        or len(candidate_cells[0]) != 3
        or any(type(value) is not str or not value for value in candidate_cells[0])
        or type(candidate_ledgers) is not dict
        or set(candidate_ledgers) != {candidate_cells[0]}
        or type(candidate_ledgers[candidate_cells[0]]) is not list
        or not 0 < len(candidate_ledgers[candidate_cells[0]]) <= max_total_blocks
    ):
        raise ValueError("invalid bounded FILE ledger pins")
    ledger_count = 0
    for entry in candidate_ledgers[candidate_cells[0]]:
        if (
            type(entry) is not dict
            or set(entry) != {"id", "coordinate", "order", "blocks"}
            or type(entry["id"]) is not str
            or len(entry["id"]) > 128
            or type(entry["coordinate"]) is not int
            or type(entry["order"]) is not str
            or len(entry["order"]) > 32
            or type(entry["blocks"]) is not list
            or len(entry["blocks"]) > max_total_blocks
            or any(type(pin) is not str or len(pin) != 64 for pin in entry["blocks"])
        ):
            raise ValueError("invalid bounded FILE ledger pins")
        ledger_count += len(entry["blocks"])
        if ledger_count > max_total_blocks:
            raise ValueError("FILE ledger pin count exceeds bound")
    adapters = {
        "scan_ledger",
        "cpu_adapter",
        "tcp_adapter",
        "file_adapter",
        "cancel_pressure",
    }
    args = {
        k: (v.copy() if type(v) is dict else v) if k in adapters else copy.deepcopy(v)
        for k, v in resolver_args.items()
    }
    cells, pins = args.get("expected_cells"), args.get("plan_pins")
    if (
        type(cells) is not list
        or len(cells) != 1
        or type(cells[0]) is not tuple
        or len(cells[0]) != 3
        or cells[0][0] != "file"
        or type(pins) is not dict
        or pins.get(cells[0]) != hashlib.sha256(plan_bytes).hexdigest()
    ):
        raise ValueError("FILE plan pin or identity mismatch")
    try:
        envelope = json.loads(
            plan_bytes, object_pairs_hook=_object, parse_constant=_nonfinite
        )
        plan = envelope["plan"]
        geometry, slots = plan["geometry"], plan["slots"]
        if (
            envelope["format"] != "successor-native-score-plan-v2"
            or tuple(plan["cell"]) != cells[0]
            or plan["phase"] != args["expected_phase"]
            or type(slots) is not list
            or not slots
            or type(geometry["blocks"]) is not int
            or geometry["blocks"] <= 0
            or len(slots) * geometry["blocks"] > max_total_blocks
            or sum(slot["id"] == slot_id for slot in slots) != 1
            or any(
                type(slot["blocks"]) is not list
                or len(slot["blocks"]) != geometry["blocks"]
                for slot in slots
            )
        ):
            raise ValueError("FILE plan scope or block count mismatch")
        native_file_cancel_binding.validate_pins_and_controls(
            [plan], args["io_ledger_pins"], args["io_bindings"]
        )
        bindings = args["io_bindings"][cells[0]]
        cpu = bindings["controls"]["cpu"]
        adapter = args["file_adapter"]
        ledgers = args["io_ledger_pins"][cells[0]]
        cutoff = geometry["measurement_ns"]
        cap = min(
            file_input_witness.MAX_CAPTURE_BYTES,
            geometry["file_bytes"],
            geometry["record_bytes"],
        )
        ledger_cap = min(file_input_witness.MAX_LEDGER_BYTES, cap)
    except (KeyError, TypeError, IndexError, json.JSONDecodeError) as error:
        raise ValueError("malformed FILE rank plan") from error
    scope = dict(slot=slot_id, arm=arm, source="offer-to-completion")
    scope_key = json.dumps(scope, sort_keys=True, separators=(",", ":"))
    if len(scope_key) > 256:
        raise ValueError("FILE rank scope exceeds bound")

    def expected():
        for slot, ledger in zip(slots, ledgers, strict=True):
            for block_arm in file_arm.ARMS:
                for ordinal, (block, ledger_pin) in enumerate(
                    zip(slot["blocks"], ledger["blocks"], strict=True)
                ):
                    yield slot, block_arm, ordinal, block, ledger_pin

    pending = iter(expected())
    seen = count = late = observations = 0
    reasons = set()
    record = struct.Struct("<q")
    with tempfile.TemporaryFile(mode="w+b", dir=scratch_dir) as spool:

        def sink(metadata, capture):
            nonlocal seen, count, late, observations
            try:
                slot, block_arm, ordinal, block, ledger_pin = next(pending)
            except StopIteration as error:
                raise ValueError("extra streamed FILE block") from error
            identity = dict(
                phase=plan["phase"],
                cell=cells[0],
                slot_id=slot["id"],
                coordinate=slot["coordinate"],
                order=slot["order"],
                arm=block_arm,
                ordinal=ordinal,
            )
            if (
                type(metadata) is not dict
                or set(metadata) != set(identity) | {"sha256"}
                or any(
                    type(metadata[k]) is not type(v) or metadata[k] != v
                    for k, v in identity.items()
                )
                or type(capture) is not bytes
                or hashlib.sha256(capture).hexdigest() != metadata["sha256"]
            ):
                raise ValueError("streamed FILE block identity mismatch")
            trace = block["trace"]
            report = file_input_witness.inspect(
                file_arm._render(trace),
                ledger_pin,
                capture,
                metadata["sha256"],
                max_ledger_bytes=ledger_cap,
                max_capture_bytes=cap,
                max_offers=geometry["offers_per_block"]["file"],
                max_window_ns=cutoff,
                adapter=adapter,
                native_blocks=native_blocks,
                cpu=cpu,
                arm=file_arm.CONTRAST[block_arm],
            )
            raw = json.loads(
                capture, object_pairs_hook=_object, parse_constant=_nonfinite
            )
            if slot["id"] == slot_id and block_arm == arm:
                if type(raw.get("trace_losses")) is not int or raw["trace_losses"] != 0:
                    reasons.add("trace loss unavailable or nonzero")
                if report["status"] != "captured":
                    reasons.add("policy not exercised or capture unavailable")
                stages = raw.get("file_stages")
                if (
                    type(stages) is not list
                    or len(stages) != len(trace["offers"])
                    or any(
                        type(stage) is not dict
                        or stage.get("readback_verified") is not True
                        for stage in stages
                    )
                ):
                    reasons.add("incomplete FILE sink accounting")
                for offer, row in zip(
                    trace["offers"],
                    native_blocks.normalize("file", trace, raw),
                    strict=True,
                ):
                    if offer["offer_ns"] >= cutoff:
                        continue
                    arrival = row.get("arrival", row["submit"])
                    if arrival is None:
                        reasons.add("unsubmitted offers")
                        continue
                    if type(arrival) is not int or arrival < offer["offer_ns"]:
                        raise ValueError("invalid FILE producer timing")
                    observations += 1
                    late += arrival - offer["offer_ns"] > 250000
                    terminal, acceptance, outcome = (
                        row["terminal"],
                        row["accept"],
                        row["outcome"],
                    )
                    if outcome == "pending" or (
                        outcome != "rejected" and acceptance is None
                    ):
                        reasons.add("ambiguous FILE acceptance or terminal")
                        continue
                    if (
                        terminal is None
                        or type(terminal) is not int
                        or terminal < arrival
                    ):
                        reasons.add("ambiguous FILE acceptance or terminal")
                        continue
                    if acceptance is not None and (
                        type(acceptance) is not int
                        or not arrival <= acceptance <= terminal
                    ):
                        raise ValueError("invalid FILE acceptance chronology")
                    if outcome == "completed" and terminal <= cutoff:
                        value = terminal - offer["offer_ns"]
                        if (
                            not 0 <= value <= exact_ranks.MAX_INT64
                            or count >= max_samples
                            or 16 * (count + 1) > max_scratch_bytes
                        ):
                            raise ValueError(
                                "FILE rank observation or scratch bound exceeded"
                            )
                        if spool.write(record.pack(value)) != record.size:
                            raise OSError("short FILE observation spool write")
                        count += 1
            seen += 1

        result = resolver.resolve_native_synthetic(**args, stream_sink=sink)
        if (
            next(pending, None) is not None
            or type(result) is not dict
            or result.get("format") != "successor-native-stream-v1"
            or result.get("blocks") != seen
            or seen != 2 * len(slots) * geometry["blocks"]
        ):
            raise ValueError("incomplete streamed FILE resolution")
        if 100 * late > observations:
            reasons.add("producer-lag-p99")
        output = dict(
            format="file-observed-ranks-v1",
            scope=scope,
            status="inconclusive",
            reasons=sorted(reasons),
            distribution=None,
        )
        if reasons:
            return output
        spool.flush()
        spool.seek(0)

        def values():
            while chunk := spool.read(exact_ranks.READ_BYTES):
                if len(chunk) % record.size:
                    raise ValueError("truncated FILE observation spool")
                for (value,) in record.iter_unpack(chunk):
                    yield value

        output["distribution"] = exact_ranks.select(
            scope_key,
            values(),
            scratch_dir=scratch_dir,
            max_samples=max_samples,
            max_scratch_bytes=max_scratch_bytes // 2,
            max_working_bytes=max_working_bytes,
        )
        output["status"] = (
            "observed"
            if output["distribution"]["p99"] is not None
            else "insufficient-population"
        )
        return output
