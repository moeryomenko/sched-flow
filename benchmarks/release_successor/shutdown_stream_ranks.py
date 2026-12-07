"""Stream signed synthetic shutdown captures into exact lifecycle ranks.

The independently pinned plan, wire ledger, controls and resolver are trusted
inputs. This diagnostic establishes neither custody nor release qualification.
Embedded plans are capped at 128 MiB; a representative 10,000-block-per-slot
held-out shutdown plan is about 218 MB and cannot fit this diagnostic.
"""

import copy
import hashlib
import json
import struct
import tempfile
from collections import Counter

import exact_ranks
import pressure_replay
import shutdown_input
import shutdown_lifecycle_ranks

MAX_PLAN_BYTES = 128 * 1024 * 1024


def inspect(
    resolver,
    resolver_args,
    plan_bytes,
    ledger_pins,
    policy_controls,
    *,
    slot_id,
    arm,
    pressure,
    native_blocks,
    native_policy,
    scratch_dir,
    max_samples,
    max_scratch_bytes,
    max_working_bytes,
    max_plan_bytes,
    max_total_blocks,
):
    """Resolve every promised block and publish a single complete slot/arm scope.

    Resolver bounds cover capture and index bytes; plan metadata is resident.
    Private observation and selector scratch together use 16 bytes/sample at
    most, excluding filesystem metadata and selector working-buffer allowance.
    A later error or timeout never publishes a partial distribution.
    """
    if (
        type(resolver_args) is not dict
        or "stream_sink" in resolver_args
        or type(plan_bytes) is not bytes
        or type(max_plan_bytes) is not int
        or not 0 < len(plan_bytes) <= max_plan_bytes <= MAX_PLAN_BYTES
        or type(max_total_blocks) is not int
        or max_total_blocks <= 0
        or type(slot_id) is not str
        or not slot_id
        or len(slot_id) > 128
        or type(arm) is not str
        or arm not in ("fixed", "candidate")
        or scratch_dir is None
        or type(max_samples) is not int
        or not 0 <= max_samples <= exact_ranks.MAX_INT64
        or type(max_scratch_bytes) is not int
        or not 0 <= max_scratch_bytes <= exact_ranks.MAX_INT64
        or type(max_working_bytes) is not int
        or max_working_bytes < exact_ranks.MIN_WORKING_BYTES
        or type(policy_controls) is not dict
        or set(policy_controls) != {"cpu", "policy_evidence_version", "caller_affinity"}
        or type(policy_controls["cpu"]) is not int
        or type(policy_controls["policy_evidence_version"]) is not int
        or policy_controls["policy_evidence_version"] != 1
        or type(policy_controls["caller_affinity"]) is not list
        or not 0 < len(policy_controls["caller_affinity"]) <= 4096
        or any(
            type(cpu) is not int or cpu < 0
            for cpu in policy_controls["caller_affinity"]
        )
    ):
        raise ValueError("invalid streamed shutdown scope or bounds")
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
    policy_controls = copy.deepcopy(policy_controls)
    cells, pins = args.get("expected_cells"), args.get("plan_pins")
    if (
        type(cells) is not list
        or len(cells) != 1
        or type(cells[0]) is not tuple
        or len(cells[0]) != 3
        or cells[0][0] != "shutdown"
        or type(pins) is not dict
        or pins.get(cells[0]) != hashlib.sha256(plan_bytes).hexdigest()
    ):
        raise ValueError("shutdown plan pin or cell mismatch")
    try:
        envelope = json.loads(
            plan_bytes,
            object_pairs_hook=pressure_replay._object,
            parse_constant=pressure_replay._nonfinite,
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
            or type(policy_controls) is not dict
            or type(policy_controls.get("cpu")) is not int
            or geometry["placement"] != [policy_controls["cpu"]]
            or type(policy_controls.get("policy_evidence_version")) is not int
            or policy_controls["policy_evidence_version"] != 1
        ):
            raise ValueError("shutdown plan scope, control or count mismatch")
        if type(ledger_pins) is not list or len(ledger_pins) != len(slots):
            raise ValueError("shutdown ledger pin coverage mismatch")
        for entry in ledger_pins:
            if (
                type(entry) is not dict
                or set(entry) != {"id", "coordinate", "order", "blocks"}
                or type(entry["id"]) is not str
                or len(entry["id"]) > 128
                or type(entry["coordinate"]) is not int
                or type(entry["order"]) is not str
                or len(entry["order"]) > 32
                or type(entry["blocks"]) is not list
                or len(entry["blocks"]) != geometry["blocks"]
                or any(
                    type(pin) is not str or len(pin) != 64 for pin in entry["blocks"]
                )
            ):
                raise ValueError("invalid bounded shutdown ledger pins")
        ledger_pins = copy.deepcopy(ledger_pins)
        for slot, entry in zip(slots, ledger_pins, strict=True):
            if (
                type(entry) is not dict
                or set(entry) != {"id", "coordinate", "order", "blocks"}
                or any(
                    type(entry[k]) is not type(slot[k]) or entry[k] != slot[k]
                    for k in ("id", "coordinate", "order")
                )
                or type(entry["blocks"]) is not list
                or len(entry["blocks"]) != len(slot["blocks"])
            ):
                raise ValueError("shutdown ledger pin slot mismatch")
            for block, pin in zip(slot["blocks"], entry["blocks"], strict=True):
                wire = shutdown_input.wire(block["trace"]).encode("ascii")
                if type(pin) is not str or hashlib.sha256(wire).hexdigest() != pin:
                    raise ValueError("shutdown ledger pin mismatch")
    except (KeyError, TypeError, IndexError, json.JSONDecodeError) as error:
        raise ValueError("malformed shutdown plan") from error
    scope = dict(slot=slot_id, arm=arm, source="seal-start-to-quiescence")
    scope_key = json.dumps(scope, sort_keys=True, separators=(",", ":"))
    if len(scope_key) > 256:
        raise ValueError("shutdown lifecycle scope exceeds bound")

    def expected():
        for slot in slots:
            for block_arm in ("fixed", "candidate"):
                for ordinal, block in enumerate(slot["blocks"]):
                    yield slot, block_arm, ordinal, block

    pending = iter(expected())
    seen = count = 0
    hard_timeout = False
    reasons = set()
    observed, late = Counter(), Counter()
    record = struct.Struct("<q")
    with tempfile.TemporaryFile(mode="w+b", dir=scratch_dir) as spool:

        def sink(metadata, capture):
            nonlocal seen, count, hard_timeout
            try:
                slot, block_arm, ordinal, block = next(pending)
            except StopIteration as error:
                raise ValueError("extra streamed shutdown block") from error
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
                raise ValueError("streamed shutdown block identity mismatch")
            value, block_reasons, timed_out, block_observed, block_late = (
                shutdown_lifecycle_ranks._observe(
                    block,
                    capture,
                    metadata["sha256"],
                    plan["cell"][2],
                    block_arm,
                    policy_controls,
                    pressure=pressure,
                    native_blocks=native_blocks,
                    native_policy=native_policy,
                )
            )
            if slot["id"] == slot_id and block_arm == arm:
                reasons.update(block_reasons)
                hard_timeout |= timed_out
                observed.update(block_observed)
                late.update(block_late)
                if value is not None:
                    if (
                        type(value) is not int
                        or not 0 <= value <= exact_ranks.MAX_INT64
                        or count >= max_samples
                        or 16 * (count + 1) > max_scratch_bytes
                    ):
                        raise ValueError(
                            "streamed shutdown observation or scratch bound exceeded"
                        )
                    if spool.write(record.pack(value)) != record.size:
                        raise OSError("short lifecycle spool write")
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
            raise ValueError("incomplete streamed shutdown resolution")
        if any(100 * late[k] > n for k, n in observed.items()):
            reasons.add("producer-lag-p99")
        report = dict(
            format="shutdown-lifecycle-ranks-v1",
            scope=scope,
            status="hard-failure" if hard_timeout else "inconclusive",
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
                    raise ValueError("truncated lifecycle spool")
                for (value,) in record.iter_unpack(chunk):
                    yield value

        report["distribution"] = exact_ranks.select(
            scope_key,
            values(),
            scratch_dir=scratch_dir,
            max_samples=max_samples,
            max_scratch_bytes=max_scratch_bytes // 2,
            max_working_bytes=max_working_bytes,
        )
        report["status"] = (
            "observed"
            if report["distribution"]["p99"] is not None
            else "insufficient-population"
        )
        return report
