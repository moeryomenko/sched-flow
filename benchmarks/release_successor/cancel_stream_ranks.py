"""Streaming synthetic signed cancellation timing diagnostic.

The resolver and frozen adapters are trusted inputs. Results describe one
slot/arm/phase only and do not establish custody or release qualification.
"""

import copy
import hashlib
import json
import struct
import tempfile
from collections import Counter

import cancel_arm
import cancel_observed_ranks
import cancel_pairs
import exact_ranks
from pressure_replay import _nonfinite, _object


def inspect(
    resolver,
    resolver_args,
    plan_bytes,
    *,
    slot_id,
    arm,
    phase,
    native_policy,
    native_blocks,
    scratch_dir,
    max_samples,
    max_scratch_bytes,
    max_working_bytes,
    max_plan_bytes,
):
    """Resolve all signed blocks, then publish exact ranks for one scope.

    At most one capture is resident in this module. The two simultaneous
    private observation spools use at most 16 bytes per selected sample;
    selector working memory and resolver input limits are separate bounds.
    Caller-supplied resolver, adapters, pins and scratch directory are trusted.
    """
    if (
        type(resolver_args) is not dict
        or "stream_sink" in resolver_args
        or type(plan_bytes) is not bytes
        or type(max_plan_bytes) is not int
        or not 0 < len(plan_bytes) <= max_plan_bytes
        or type(slot_id) is not str
        or not slot_id
        or len(slot_id) > 256
        or type(arm) is not str
        or arm not in cancel_observed_ranks.POLICIES
        or type(phase) is not str
        or phase not in cancel_observed_ranks.PHASES
        or scratch_dir is None
        or type(max_samples) is not int
        or not 0 <= max_samples <= exact_ranks.MAX_INT64
        or type(max_scratch_bytes) is not int
        or not 0 <= max_scratch_bytes <= exact_ranks.MAX_INT64
        or type(max_working_bytes) is not int
        or max_working_bytes < exact_ranks.MIN_WORKING_BYTES
    ):
        raise ValueError("invalid streamed cancellation rank scope or bounds")
    adapters = {
        "scan_ledger",
        "cpu_adapter",
        "tcp_adapter",
        "file_adapter",
        "cancel_pressure",
    }
    args = {
        key: (
            (value.copy() if type(value) is dict else value)
            if key in adapters
            else copy.deepcopy(value)
        )
        for key, value in resolver_args.items()
    }
    cells = args.get("expected_cells")
    pins = args.get("plan_pins")
    if (
        type(cells) is not list
        or len(cells) != 1
        or type(cells[0]) is not tuple
        or len(cells[0]) != 3
        or cells[0][0] != "cancel"
        or type(pins) is not dict
        or pins.get(cells[0]) != hashlib.sha256(plan_bytes).hexdigest()
    ):
        raise ValueError("cancellation plan pin or cell mismatch")
    try:
        envelope = json.loads(
            plan_bytes, object_pairs_hook=_object, parse_constant=_nonfinite
        )
        plan = envelope["plan"]
        if (
            envelope["format"] != "successor-native-score-plan-v2"
            or tuple(plan["cell"]) != cells[0]
            or plan["phase"] != args["expected_phase"]
        ):
            raise ValueError("cancellation plan scope mismatch")
        slots = plan["slots"]
        geometry = plan["geometry"]
        if (
            type(slots) is not list
            or not slots
            or len(slots) > cancel_arm.MAX_BLOCKS
            or type(geometry["blocks"]) is not int
            or geometry["blocks"] <= 0
            or len(slots) * geometry["blocks"] > cancel_arm.MAX_BLOCKS
            or sum(slot["id"] == slot_id for slot in slots) != 1
        ):
            raise ValueError("cancellation plan block bound or scope mismatch")
        if any(
            type(slot["blocks"]) is not list
            or len(slot["blocks"]) != geometry["blocks"]
            for slot in slots
        ):
            raise ValueError("cancellation plan block coverage mismatch")
        pressure = args["cancel_pressure"]
        cutoff = geometry["measurement_ns"]
        cpu = args["io_bindings"][cells[0]]["controls"]["cpu"]
    except (KeyError, TypeError, IndexError, json.JSONDecodeError) as error:
        raise ValueError("malformed cancellation plan") from error
    scope = dict(slot=slot_id, arm=arm, phase=phase, source="stop-to-payload-return")
    scope_key = json.dumps(scope, sort_keys=True, separators=(",", ":"))
    if len(scope_key) > 256:
        raise ValueError("cancellation rank scope exceeds bound")

    def expected():
        for slot in slots:
            for block_arm in ("fixed", "candidate"):
                for ordinal, block in enumerate(slot["blocks"]):
                    yield slot, block_arm, ordinal, block

    pending = iter(expected())
    seen = 0
    count = 0
    reasons = set()
    observed, late = Counter(), Counter()
    record = struct.Struct("<q")
    with tempfile.TemporaryFile(mode="w+b", dir=scratch_dir) as spool:

        def sink(metadata, capture):
            nonlocal seen, count
            try:
                slot, block_arm, ordinal, block = next(pending)
            except StopIteration as error:
                raise ValueError("extra streamed cancellation block") from error
            expected_meta = dict(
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
                or set(metadata) != set(expected_meta) | {"sha256"}
                or any(
                    type(metadata[k]) is not type(v) or metadata[k] != v
                    for k, v in expected_meta.items()
                )
                or type(capture) is not bytes
                or hashlib.sha256(capture).hexdigest() != metadata["sha256"]
            ):
                raise ValueError("streamed cancellation block identity mismatch")
            trace = block["trace"]
            wire = cancel_pairs._wire(trace, pressure)
            promise = dict(
                ordinal=0,
                wire_sha256=hashlib.sha256(wire).hexdigest(),
                capture_sha256=metadata["sha256"],
            )
            data = dict(ordinal=0, trace=trace, wire=wire, capture=capture)
            audit = cancel_arm.aggregate(
                [promise],
                [data],
                cutoff_ns=cutoff,
                cpu=cpu,
                policy=cancel_observed_ranks.POLICIES[block_arm],
                budget=len(wire) + len(capture),
                pressure=pressure,
                native_policy=native_policy,
                include_trace_loss=True,
            )["blocks"][0]
            if slot["id"] == slot_id and block_arm == arm:
                block_reasons = set()
                if audit["trace_loss_count"] != 0:
                    block_reasons.add("trace loss unavailable or nonzero")
                if not audit["policy_exercised"]:
                    block_reasons.add("policy not exercised")
                if audit["dispositions"].get("unsubmitted") != 0:
                    block_reasons.add("unsubmitted offers")
                reasons.update(block_reasons)
                if not block_reasons:
                    try:
                        for value in cancel_observed_ranks._observations(
                            trace, capture, cutoff, phase, native_blocks, observed, late
                        ):
                            if (
                                type(value) is not int
                                or not 0 <= value <= exact_ranks.MAX_INT64
                                or count >= max_samples
                                or 16 * (count + 1) > max_scratch_bytes
                            ):
                                raise ValueError(
                                    "streamed rank observation or scratch bound exceeded"
                                )
                            if spool.write(record.pack(value)) != record.size:
                                raise OSError("short observation spool write")
                            count += 1
                    except (
                        KeyError,
                        TypeError,
                        IndexError,
                        json.JSONDecodeError,
                    ) as error:
                        raise ValueError(
                            "malformed normalized cancellation timing"
                        ) from error
            seen += 1

        result = resolver.resolve_native_synthetic(**args, stream_sink=sink)
        if (
            next(pending, None) is not None
            or type(result) is not dict
            or result.get("format") != "successor-native-stream-v1"
            or result.get("blocks") != seen
            or seen != 2 * len(slots) * geometry["blocks"]
        ):
            raise ValueError("incomplete streamed cancellation resolution")
        report = dict(
            format="cancel-observed-ranks-v1",
            scope=scope,
            status="inconclusive",
            reasons=sorted(reasons),
            distribution=None,
        )
        if reasons:
            return report
        spool.flush()
        spool.seek(0)

        def values():
            while chunk := spool.read(exact_ranks.READ_BYTES):
                if len(chunk) % record.size:
                    raise ValueError("truncated observation spool")
                for (value,) in record.iter_unpack(chunk):
                    yield value

        distribution = exact_ranks.select(
            scope_key,
            values(),
            scratch_dir=scratch_dir,
            max_samples=max_samples,
            max_scratch_bytes=max_scratch_bytes // 2,
            max_working_bytes=max_working_bytes,
        )
        report["distribution"] = distribution
        if any(100 * late[k] > n for k, n in observed.items()) or 100 * sum(
            late.values()
        ) > sum(observed.values()):
            report["reasons"] = ["producer-lag-p99"]
        else:
            report["status"] = (
                "observed"
                if distribution["p99"] is not None
                else "insufficient-population"
            )
        return report
