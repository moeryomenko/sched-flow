"""Replay bounded development FILE and ordinary TCP workload pairs."""

import argparse
from bisect import bisect_right
import errno
import hashlib
import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from evaluate import describe, read_json
from profiling import native_command, read_native_capture
from scan_ledger import MAX_WINDOW_NS

MAX_OFFERS = 64
ARMS = {"file": ("fixed", "repeat", "wait-for-offer"), "tcp": ("one-shot", "multishot")}
FILE_BLOCK_BYTES = 4096
TCP_FRAME_BYTES = 257
TCP_CHUNK_BYTES = 4096
TCP_BUFFER_ENTRIES = 8
TCP_SEND_REJECTIONS = {errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR}
OFFER_TIMESTAMPS = (
    "attempt_ns",
    "accept_ns",
    "reject_ns",
    "expire_ns",
    "failed_ns",
    "delivery_ns",
)


def integer(record, key, minimum=0, maximum=None):
    value = record[key]
    if (
        type(value) is not int
        or value < minimum
        or (maximum is not None and value > maximum)
    ):
        raise ValueError(f"{key} is outside the native capture range")
    return value


def check_counts(record, **expected):
    for key, count in expected.items():
        if integer(record, key) != count:
            raise ValueError(f"{key} disagrees with native capture accounting")


def check_native_offers(trace, rows):
    """Validate the producer's attempt prefix and full-drain observations."""
    if not isinstance(rows, list) or len(rows) != len(trace["offers"]):
        raise ValueError("missing or extra I/O capture rows")
    cutoff = trace["window_ns"]
    previous_attempt = 0
    missed = False
    for row in rows:
        integer(row, "confirmed_bytes")
        if type(row["error"]) is not int:
            raise ValueError("invalid native I/O error code")
        for key in OFFER_TIMESTAMPS:
            if key in row:
                integer(row, key)
        if "attempt_ns" not in row:
            missed = True
            if row["confirmed_bytes"] or row["error"]:
                raise ValueError("unattempted I/O offer has effects")
            continue
        if missed or not previous_attempt <= row["attempt_ns"] < cutoff:
            raise ValueError("I/O attempts must be an ordered prefix before cutoff")
        previous_attempt = row["attempt_ns"]
        if not any(key in row for key in OFFER_TIMESTAMPS[2:]):
            raise ValueError(
                f"attempted offer {row['id']} has no terminal observation after drain"
            )


def generate(
    kind,
    seed=29,
    count=12,
    spacing_ns=2_000_000,
    window_ns=50_000_000,
    deadline_ns=15_000_000,
):
    if not 1 <= count <= MAX_OFFERS or spacing_ns < 0:
        raise ValueError("invalid I/O offer geometry")
    trace = {
        "version": 1,
        "split": "native-io-dev",
        "kind": kind,
        "seed": seed,
        "window_ns": window_ns,
        "offers": [
            {
                "id": index,
                "offer_ns": index * spacing_ns,
                "deadline_ns": index * spacing_ns + deadline_ns,
            }
            for index in range(count)
        ],
    }
    validate_ledger(trace)
    return trace


def validate_ledger(trace):
    version, split, kind, seed, window, offers = (
        trace[key]
        for key in ("version", "split", "kind", "seed", "window_ns", "offers")
    )
    if not (
        type(version) is int
        and version == 1
        and split == "native-io-dev"
        and kind in ARMS
        and type(seed) is int
        and 0 <= seed < 2**32
        and type(window) is int
        and 0 < window <= MAX_WINDOW_NS
        and isinstance(offers, list)
        and 1 <= len(offers) <= MAX_OFFERS
    ):
        raise ValueError("invalid I/O development ledger")
    previous = 0
    for index, row in enumerate(offers):
        job_id, arrival, deadline = (
            row[key] for key in ("id", "offer_ns", "deadline_ns")
        )
        if not (
            all(type(value) is int for value in (job_id, arrival, deadline))
            and job_id == index
            and previous <= arrival < window
            and 0 < deadline - arrival <= MAX_WINDOW_NS
        ):
            raise ValueError(f"invalid I/O offer at row {index}")
        previous = arrival


def reconcile(trace, rows):
    """Classify every scheduled ID at cutoff; retain late outcomes in raw rows."""
    offered = trace["offers"]
    cutoff = trace["window_ns"]
    kind = trace["kind"]
    if len(offered) != len(rows):
        raise ValueError("missing or extra I/O capture rows")
    counts = dict.fromkeys(
        (
            "attempted",
            "accepted_observed",
            "never_submitted",
            "rejected",
            "expired",
            "failed",
            "completed",
            "unfinished",
            "on_time",
            "due",
            "deadline_failures",
        ),
        0,
    )
    lags, ages, missing_ages, latency = [], [], [], []
    for offer, row in zip(offered, rows, strict=True):
        attempt, accept, reject, expire, failure, delivery = (
            row.get(name) for name in OFFER_TIMESTAMPS
        )
        arrival, deadline = offer["offer_ns"], offer["deadline_ns"]
        ended = [
            time for time in (reject, expire, failure, delivery) if time is not None
        ]
        observed = ended + ([accept] if accept is not None else [])
        if (
            type(row["id"]) is not int
            or row["id"] != offer["id"]
            or (attempt is not None and (type(attempt) is not int or attempt < arrival))
            or any(
                type(time) is not int or attempt is None or time < attempt
                for time in observed
            )
            or len(ended) > 1
            or (reject is not None and accept is not None)
            or (
                expire is not None
                and (accept is None or expire < max(accept, deadline))
            )
            or (failure is not None and (accept is None or failure < accept))
            or (
                delivery is not None
                and (accept is None or (kind == "file" and delivery < accept))
            )
        ):
            raise ValueError(f"impossible I/O observation for offer {offer['id']}")
        due = deadline <= cutoff
        counts["due"] += due
        counts["deadline_failures"] += due and (delivery is None or delivery > deadline)
        if attempt is None or attempt >= cutoff:
            counts["never_submitted"] += 1
            missing_ages.append(cutoff - arrival)
            continue
        counts["attempted"] += 1
        counts["accepted_observed"] += accept is not None and accept <= cutoff
        lags.append(attempt - arrival)
        if reject is not None and reject <= cutoff:
            counts["rejected"] += 1
        elif expire is not None and expire <= cutoff:
            counts["expired"] += 1
        elif failure is not None and failure <= cutoff:
            counts["failed"] += 1
        elif delivery is not None and delivery <= cutoff:
            counts["completed"] += 1
            counts["on_time"] += delivery <= deadline
            latency.append(delivery - arrival)
        else:
            counts["unfinished"] += 1
            ages.append(cutoff - arrival)
    return counts | {
        "offered": len(offered),
        "offered_per_second": len(offered) * 1_000_000_000 / cutoff,
        "completed_per_second": counts["completed"] * 1_000_000_000 / cutoff,
        "oldest_unfinished_age_ns": max(ages, default=None),
        "producer_lag_ns": describe(lags),
        "offer_to_delivery_ns": describe(latency),
        "unfinished_age_ns": describe(ages),
        "unsubmitted_age_ns": describe(missing_ages),
    }


def single(records, event, stage=None):
    entries = [
        row for row in records if row["event"] == event and row.get("stage") == stage
    ]
    if len(entries) != 1:
        raise ValueError(f"expected exactly one FILE {stage or 'root'} {event}")
    return integer(entries[0], "ns")


def native_delays(records, stage, ready, end):
    requests = defaultdict(dict)
    for row in records:
        event = row["event"]
        if row.get("stage") == stage and event in ("native_committed", "native_result"):
            request = row["logical_request"], row["native_request"]
            if not all(request) or event in requests[request]:
                raise ValueError(f"duplicate or invalid FILE native {event}")
            requests[request][event] = row["ns"]
    if not requests:
        raise ValueError(f"missing FILE native request for {stage}")
    for pair in requests.values():
        if len(pair) != 2:
            raise ValueError(f"unpaired FILE native request for {stage}")
        commit, seen = pair["native_committed"], pair["native_result"]
        if not ready <= commit <= seen <= end:
            raise ValueError(f"invalid FILE native interval for {stage}")
        yield seen - commit


def file_delays(result, *, hardware=False):
    """Reconcile FILE stage boundaries and describe the observed intervals."""
    offers = result["offers"]
    stages = result["file_stages"]
    if not isinstance(stages, list) or len(stages) != len(offers):
        raise ValueError("incomplete FILE capture")
    backend = (
        "managed-hardware-buffered-file-avx2"
        if hardware
        else "managed-buffered-file-avx2"
    )
    if result["backend"] != backend:
        raise ValueError("unexpected FILE backend")
    integer(result, "runtime_backing_bytes", 1)
    arena_capacity = 2 * FILE_BLOCK_BYTES
    check_counts(
        result,
        trace_losses=0,
        arena_capacity_bytes=arena_capacity,
        scratch_file_bytes=arena_capacity * len(offers),
        max_fixture_descriptors=4,
        max_active_flows=1,
    )
    integer(result, "peak_retained_bytes", 0, arena_capacity)
    shutdown = integer(result, "shutdown_ns")
    joined = integer(result, "joined_ns", shutdown)
    reclaimed = integer(result, "reclaimed_ns", joined)
    all_records = defaultdict(list)
    for row in result["runtime_trace"]:
        all_records[integer(row, "id", 0, len(offers) - 1)].append(row)
    samples = defaultdict(list)
    runtime_id = admitted = 0
    successes = 0
    slot_available = 0
    last_readback = reclaimed
    for offer, stage in zip(offers, stages, strict=True):
        job_id = offer["id"]
        rows = all_records[job_id]
        if integer(stage, "id") != job_id:
            raise ValueError("FILE stage ID mismatch")
        for key in OFFER_TIMESTAMPS:
            if key in offer and offer[key] > shutdown:
                raise ValueError("FILE offer observation after shutdown began")
        if "send_start_ns" in offer:
            raise ValueError("FILE offer has a TCP send timestamp")
        read_bytes = integer(stage, "confirmed_read_bytes", 0, FILE_BLOCK_BYTES)
        written = integer(offer, "confirmed_bytes", 0, FILE_BLOCK_BYTES)
        accepted = "accept_ns" in offer
        success = "delivery_ns" in offer
        failure_stage = stage.get("failure_stage")
        if ("failure_stage" in stage) != (accepted and not success) or (
            "failure_stage" in stage
            and failure_stage not in ("read", "transform", "write", "close")
        ):
            raise ValueError("invalid FILE failure stage")
        if accepted != ("descriptor_closed_observed_ns" in stage) or success != (
            "output_return_ns" in stage
        ):
            raise ValueError(
                "FILE descriptor or lease ownership disagrees with admission"
            )
        if (not accepted and (read_bytes or written)) or (success and offer["error"]):
            raise ValueError("FILE bytes or error disagrees with offer outcome")
        if failure_stage in ("read", "transform") and written:
            raise ValueError("FILE write bytes reported before the write stage")
        readback = stage["readback_verified"]
        if type(readback) is not bool or readback != ("readback_ns" in stage):
            raise ValueError("invalid FILE readback observation")
        # A failed write can have unknown effects. The receipt contains no
        # independent effect-state field, so only require known readback.
        if readback:
            last_readback = integer(stage, "readback_ns", last_readback)
        elif failure_stage != "write":
            raise ValueError("missing FILE readback of a known sink range")
        if "start_ns" not in stage:
            if (
                rows
                or "callback_ns" in stage
                or accepted
                or (
                    "attempt_ns" in offer
                    and ("reject_ns" not in offer or offer["error"] != errno.EBUSY)
                )
            ):
                raise ValueError("invalid FILE offer that never reached the runtime")
            continue
        runtime_id += 1
        if not rows or any(integer(row, "runtime_offer") != runtime_id for row in rows):
            raise ValueError("FILE runtime offer ID mismatch")
        start = integer(
            stage, "start_ns", max(slot_available, offer["attempt_ns"]), shutdown
        )
        callback = integer(stage, "callback_ns", start, shutdown)
        if any(not start <= integer(row, "ns") <= callback for row in rows):
            raise ValueError("FILE trace event outside sender lifetime")
        started = single(rows, "offered")
        samples["mailbox_to_sender_start_ns"].append(start - offer["attempt_ns"])
        slot_available = callback
        if "reject_ns" in offer:
            if (
                len(rows) != 2
                or not started
                <= single(rows, "rejected")
                <= callback
                == offer["reject_ns"]
            ):
                raise ValueError("invalid FILE runtime rejection")
            continue
        if any(row["event"] == "rejected" for row in rows):
            raise ValueError("FILE runtime rejected an accepted offer")
        admitted += 1
        accepted_ns = single(rows, "accepted")
        cleanup_end = single(rows, "node_terminal", "close")
        references_released = single(rows, "memory_released")
        dispatched_delivery = single(rows, "receiver_delivered")
        terminal_key = (
            "delivery_ns"
            if success
            else "expire_ns" if "expire_ns" in offer else "failed_ns"
        )
        descriptor_check = integer(
            stage, "descriptor_closed_observed_ns", callback, shutdown
        )
        if not (
            started
            <= accepted_ns
            == offer["accept_ns"]
            <= cleanup_end
            <= references_released
            <= dispatched_delivery
            <= callback
            == offer[terminal_key]
        ):
            raise ValueError(
                "invalid FILE acceptance, cleanup, reference release or delivery"
            )
        samples["receiving_callback_after_delivery_event_ns"].append(
            callback - dispatched_delivery
        )
        slot_available = descriptor_check
        if not success:
            continue
        successes += 1
        slot_available = integer(stage, "output_return_ns", descriptor_check, shutdown)
        if not read_bytes == written == FILE_BLOCK_BYTES:
            raise ValueError(
                "FILE successful result did not match readback or lease retirement"
            )
        previous = accepted_ns
        for node in ("read", "transform", "write", "close"):
            ready = single(rows, "dependency_ready", node)
            end = single(rows, "node_terminal", node)
            if not previous <= ready <= end:
                raise ValueError(f"invalid FILE dependency for {node}")
            samples[f"{node}_ready_to_terminal_ns"].append(end - ready)
            previous = end
            if node in ("transform", "close"):
                begin = single(rows, "execution_started", node)
                finish = single(rows, "execution_ended", node)
                if not ready <= begin <= finish <= end:
                    raise ValueError(f"invalid FILE execution interval for {node}")
                samples[f"{node}_execution_ns"].append(finish - begin)
            else:
                samples[f"{node}_commit_to_result_ns"].extend(
                    native_delays(rows, node, ready, end)
                )
    check_counts(
        result,
        verified_writes=successes,
        peak_retained_bytes=arena_capacity if runtime_id else 0,
    )
    check_counts(
        result["runtime_counts"],
        offered=runtime_id,
        accepted=admitted,
        rejected=runtime_id - admitted,
        delivered=admitted,
    )
    return {name: describe(values) for name, values in samples.items()}


def tcp_frame_size(frame_bytes, mixed_service, offer_id):
    return 64 if mixed_service and offer_id % 2 == 0 else frame_bytes


def tcp_delays(
    result,
    *,
    frame_bytes=TCP_FRAME_BYTES,
    cancel_probe=False,
    receive_pause_ns=None,
    mixed_service=False,
):
    """Reconcile the ordinary backend, frame bytes and serial chunk ownership."""
    offers = result["offers"]
    requested = result["requested_backend"]
    actual = result["actual_backend"]
    if (
        requested != result["arm"]
        or actual not in ("one-shot", requested)
        or result["fallback"] is not (actual != requested)
    ):
        raise ValueError("inconsistent TCP backend or fallback")
    check_counts(
        result,
        frame_bytes=frame_bytes,
        wire_offer_capacity_bytes=sum(
            tcp_frame_size(frame_bytes, mixed_service, i) for i in range(len(offers))
        ),
        provider_buffer_entries=TCP_BUFFER_ENTRIES,
        provider_buffer_entry_bytes=TCP_CHUNK_BYTES,
    )
    integer(result, "producer_socket_send_buffer_bytes", 1)
    if cancel_probe:
        canceled = result["receive_cancellation"]
        if canceled.get("status") != "stopped":
            raise ValueError("TCP receive cancellation did not deliver stopped")
        integer(canceled, "pending_ns")
        integer(canceled, "stop_to_callback_ns")
    elif "receive_cancellation" in result:
        raise ValueError("unexpected TCP receive cancellation diagnostic")
    if receive_pause_ns is not None:
        pressure = result["backpressure"]
        check_counts(pressure, receive_pause_ns=receive_pause_ns)
        integer(pressure, "receive_resumed_ns", receive_pause_ns)
        integer(pressure, "partial_sends_completed", 0, len(offers))
        integer(pressure, "blocked_retries")
    elif "backpressure" in result:
        raise ValueError("unexpected TCP receive pause diagnostic")

    # EOF can precede the producer's half-close syscall return. The main
    # thread then joins the producer before closing its descriptor.
    half_close = integer(result, "half_close_start_ns")
    half_closed = integer(result, "half_close_return_ns", half_close)
    eof = integer(result, "eof_ns", half_close)
    producer_closed = integer(result, "producer_close_ns", max(eof, half_closed))
    sticky_eof = integer(result, "sticky_eof_ns", producer_closed)
    closing = integer(result, "stream_close_start_ns", sticky_eof)
    closed = integer(result, "stream_close_callback_ns", closing)
    retired = integer(result, "context_retired_ns", closed)

    send, frame_starts, frame_deliveries, frame_ends = [], [], [], []
    previous_send_return = previous_delivery = partials = retries = 0
    for row in offers:
        size = tcp_frame_size(frame_bytes, mixed_service, row["id"])
        if "initial_partial_bytes" in row or "send_blocked_retries" in row:
            if receive_pause_ns is None or "accept_ns" not in row:
                raise ValueError("unverified partial TCP send")
            integer(row, "initial_partial_bytes", 1, size - 1)
            retries += integer(row, "send_blocked_retries")
            partials += 1
        if "attempt_ns" not in row:
            if "send_start_ns" in row:
                raise ValueError("unattempted TCP offer has a send timestamp")
            continue
        if "expire_ns" in row or "failed_ns" in row:
            raise ValueError(
                "TCP successful drain cannot report per-frame expiry or failure"
            )
        start = integer(row, "send_start_ns", row["attempt_ns"])
        if "reject_ns" in row:
            returned = row["reject_ns"]
            if row["confirmed_bytes"] or row["error"] not in TCP_SEND_REJECTIONS:
                raise ValueError("TCP rejection must be a no-effect send failure")
        else:
            returned = row["accept_ns"]
            if row["confirmed_bytes"] != size or row["error"]:
                raise ValueError("TCP accepted offer must send one whole frame")
            previous_delivery = integer(
                row, "delivery_ns", max(start, previous_delivery), eof
            )
            frame_ends.append((frame_ends[-1] if frame_ends else 0) + size)
            frame_starts.append(start)
            frame_deliveries.append(previous_delivery)
        if (
            not previous_send_return
            <= row["attempt_ns"]
            <= start
            <= returned
            <= half_close
        ):
            raise ValueError("invalid TCP send interval or send after half-close")
        send.append(returned - start)
        previous_send_return = returned
    if receive_pause_ns is not None:
        check_counts(
            pressure, partial_sends_completed=partials, blocked_retries=retries
        )

    chunks = result["chunks"]
    if not isinstance(chunks, list):
        raise ValueError("TCP chunks must be a list")
    expected_bytes = frame_ends[-1] if frame_ends else 0
    check_counts(
        result,
        verified_frames=len(frame_deliveries),
        received_bytes=expected_bytes,
        peak_application_chunk_leases=min(len(chunks), 2),
    )
    # The first `next` can be attached before the scheduled-offer origin.
    # All later attachments follow the preceding chunk's processing.
    previous_chunk_end = -10_000_000
    if receive_pause_ns is not None:
        previous_chunk_end = pressure["receive_resumed_ns"]
    received = 0
    next_wait, leases = [], []
    for index, chunk in enumerate(chunks):
        if integer(chunk, "id") != index:
            raise ValueError("TCP chunk IDs must be contiguous")
        begin = integer(chunk, "next_start_ns", previous_chunk_end)
        delivered = integer(chunk, "delivered_ns", max(0, begin), eof)
        if index == 0:
            returned = integer(chunk, "lease_return_ns", retired)
            # The first lease stays live, but its frames must be processed
            # before the next attachment (or before EOF if no more chunks).
            chunk_end = chunks[1]["next_start_ns"] if len(chunks) > 1 else eof
            previous_chunk_end = delivered
        else:
            returned = integer(chunk, "lease_return_ns", delivered, eof)
            chunk_end = previous_chunk_end = returned

        before = bisect_right(frame_ends, received)
        received += integer(chunk, "bytes", 1, TCP_CHUNK_BYTES)
        if received > expected_bytes:
            raise ValueError("TCP chunk bytes exceed the accepted frame bytes")
        # All bytes in a chunk must come from frames whose sends have started.
        if frame_starts[bisect_right(frame_ends, received - 1)] > delivered:
            raise ValueError("TCP chunk contains bytes from a send not yet started")
        after = bisect_right(frame_ends, received)
        if any(
            not delivered <= time <= chunk_end
            for time in frame_deliveries[before:after]
        ):
            raise ValueError("TCP frame delivery outside the chunk processing interval")
        next_wait.append(delivered - begin)
        leases.append(returned - delivered)
    if received != expected_bytes:
        raise ValueError("TCP chunks do not cover the accepted frames")
    return {
        "nonblocking_send_invocation_ns": describe(send),
        "next_to_chunk_delivery_ns": describe(next_wait),
        "chunk_lease_held_ns": describe(leases),
    }


def native_input(trace):
    validate_ledger(trace)
    offers = trace["offers"]
    return (
        "\n".join(
            [f"{trace['window_ns']} {trace['seed']} {len(offers)}"]
            + ["{id} {offer_ns} {deadline_ns}".format_map(offer) for offer in offers]
        )
        + "\n"
    )


def replay(
    trace_bytes,
    binary,
    arm,
    cpu,
    *,
    hardware_scratch=None,
    research_frame_bytes=None,
    cancel_probe=False,
    research_start_ns=None,
    receive_pause_ns=None,
    native_profiler=None,
    counter_output=None,
    rpc=False,
    vector_service=False,
    mixed_service=False,
):
    trace = read_json(trace_bytes)
    if arm not in ARMS[trace["kind"]]:
        raise ValueError("arm is not valid for this workload")
    hardware = hardware_scratch is not None
    argv = [str(binary.resolve()), trace["kind"], arm, str(cpu)]
    if hardware:
        if trace["kind"] != "file" or arm != "fixed":
            raise ValueError("hardware scratch requires the fixed FILE fixture")
        argv[2] = "hardware-buffered"
        argv.extend(("--hardware-scratch", str(hardware_scratch)))
    if research_frame_bytes is not None:
        if trace["kind"] != "tcp" or research_frame_bytes not in (64, 16384):
            raise ValueError(
                "research frames require TCP and a size of 64 or 16384 bytes"
            )
        argv.extend(("--research-frame-bytes", str(research_frame_bytes)))
    if rpc or vector_service or mixed_service:
        if sum((rpc, vector_service, mixed_service)) != 1:
            raise ValueError("only one TCP service profile is supported per replay")
        if trace["kind"] != "tcp" or research_frame_bytes != (64 if rpc else 16384):
            raise ValueError("service frame size does not match the TCP profile")
        argv.append(
            "--rpc"
            if rpc
            else "--vector-service" if vector_service else "--mixed-service"
        )
    if cancel_probe:
        if research_frame_bytes is None:
            raise ValueError(
                "receive cancellation requires an explicit research frame size"
            )
        argv.append("--cancel-probe")
    if research_start_ns is not None:
        if (
            research_frame_bytes is None
            or type(research_start_ns) is not int
            or research_start_ns <= 0
        ):
            raise ValueError(
                "scheduled start requires a TCP research profile and monotonic timestamp"
            )
        argv.extend(("--research-start-ns", str(research_start_ns)))
    if receive_pause_ns is not None:
        if (
            research_frame_bytes is None
            or type(receive_pause_ns) is not int
            or not 0 < receive_pause_ns < trace["window_ns"]
        ):
            raise ValueError(
                "receive pause requires a TCP research profile and must fit the window"
            )
        argv.extend(("--receive-pause-ns", str(receive_pause_ns)))
    if (native_profiler is None) != (counter_output is None):
        raise ValueError("native profiling requires a profiler and new counter path")
    if native_profiler is not None and research_frame_bytes is None:
        raise ValueError("native profiling requires the TCP research fixture")
    command = (
        native_command(native_profiler, counter_output, argv)
        if native_profiler is not None
        else argv
    )
    capture = subprocess.run(
        command,
        input=native_input(trace),
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE if hardware else None,
        timeout=15,
        check=False,
    )
    if hardware and capture.returncode == 77:
        return {
            "schema_version": 1,
            "status": "UNSUPPORTED",
            "execution_mode": "qualification",
            "reason": capture.stderr.strip(),
        }
    if hardware and capture.returncode:
        raise ValueError(capture.stderr.strip() or "hardware FILE replay failed")
    capture.check_returncode()
    result = read_json(capture.stdout)
    if (
        result["workload"] != trace["kind"]
        or result["arm"] != argv[2]
        or integer(result, "cpu") != cpu
    ):
        raise ValueError("binary reported the wrong workload, CPU or arm")
    check_native_offers(trace, result["offers"])
    summary = reconcile(trace, result["offers"])
    if (
        research_frame_bytes is not None
        and result.get("network_scope") != "ipv4-loopback-research"
    ):
        raise ValueError("missing TCP research capture scope")
    if research_frame_bytes is not None:
        accepted = integer(result, "connection_setup_to_accept_ns")
        ready = integer(result, "connection_setup_to_stream_ready_ns", accepted)
        integer(result, "connection_setup_to_close_callback_ns", ready)
    if result.get("scheduled_monotonic_origin_ns") != research_start_ns:
        raise ValueError("TCP research start differs from the requested origin")
    if rpc or vector_service or mixed_service:
        scheduled = {"rpc_service": 0, "vector_service": 0}
        for row in result["offers"]:
            if "delivery_ns" in row:
                integer(row, "response_ns", row["delivery_ns"])
                task = rpc or (mixed_service and row["id"] % 2 == 0)
                scheduled["rpc_service" if task else "vector_service"] += 1
            elif "response_ns" in row:
                raise ValueError("TCP service response without a verified request")
        for enabled, kind, scheduler, allocator in (
            (
                rpc or mixed_service,
                "rpc_service",
                "ts-fixed-pool",
                "scheduler-resource-slab",
            ),
            (
                vector_service or mixed_service,
                "vector_service",
                "ves-affine",
                "retained-f32-buffers",
            ),
        ):
            if enabled:
                report = result[kind]
                if report["scheduler"] != scheduler or report["allocator"] != allocator:
                    raise ValueError(
                        "unexpected TCP service scheduler or allocator route"
                    )
                if integer(report, "responses") != scheduled[kind]:
                    raise ValueError("TCP service response totals did not reconcile")
    if hardware:
        device = result.get("storage_device")
        if (
            not isinstance(device, str)
            or len(device.split(":")) != 2
            or not all(
                part.isascii() and part.isdecimal() for part in device.split(":")
            )
        ):
            raise ValueError("missing hardware FILE device provenance")
    result = result | {
        "ledger_sha256": hashlib.sha256(trace_bytes).hexdigest(),
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "summary": summary,
        "stage_delays": (
            file_delays(result, hardware=hardware)
            if trace["kind"] == "file"
            else tcp_delays(
                result,
                frame_bytes=research_frame_bytes or TCP_FRAME_BYTES,
                cancel_probe=cancel_probe,
                receive_pause_ns=receive_pause_ns,
                mixed_service=mixed_service,
            )
        ),
    }
    if native_profiler is not None:
        frames = integer(result, "verified_frames")
        byte_count = integer(result, "received_bytes")
        counters = read_native_capture(counter_output, useful_work=frames)
        for event in counters.get("counters", ()):
            if event["status"] == "available" and byte_count > 0:
                event["per_verified_byte"] = event["scaled"] / byte_count
        result.update(
            execution_mode="diagnostic",
            hardware_counters=counters,
            normalization_scope="whole-command-verified-deliveries-through-drain",
        )
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest="command", required=True)
    fixture = subcommands.add_parser("generate")
    fixture.add_argument("kind", choices=ARMS)
    defaults = {
        "seed": 29,
        "count": 12,
        "spacing_ns": 2_000_000,
        "window_ns": 50_000_000,
        "deadline_ns": 15_000_000,
    }
    for name, value in defaults.items():
        fixture.add_argument("--" + name.replace("_", "-"), type=int, default=value)
    run = subcommands.add_parser("replay")
    run.add_argument("trace", type=Path)
    run.add_argument("binary", type=Path)
    run.add_argument(
        "arm", choices=tuple(arm for arms in ARMS.values() for arm in arms)
    )
    run.add_argument("--cpu", type=int, required=True)
    run.add_argument("--hardware-scratch", type=Path)
    run.add_argument("--research-frame-bytes", type=int, choices=(64, 16384))
    run.add_argument("--cancel-probe", action="store_true")
    run.add_argument("--receive-pause-ns", type=int)
    args = parser.parse_args()
    try:
        if args.command == "generate":
            result = generate(
                args.kind, **{name: getattr(args, name) for name in defaults}
            )
        else:
            result = replay(
                args.trace.read_bytes(),
                args.binary,
                args.arm,
                args.cpu,
                hardware_scratch=args.hardware_scratch,
                research_frame_bytes=args.research_frame_bytes,
                cancel_probe=args.cancel_probe,
                receive_pause_ns=args.receive_pause_ns,
            )
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        parser.error(str(error))
    print(json.dumps(result, separators=(",", ":"), allow_nan=False))
    return 77 if result.get("status") == "UNSUPPORTED" else 0


if __name__ == "__main__":
    raise SystemExit(main())
