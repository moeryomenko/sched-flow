"""Replay bounded development FILE and ordinary TCP workload pairs."""

import argparse
import hashlib
import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from evaluate import describe, read_json
from scan_ledger import MAX_WINDOW_NS

MAX_OFFERS = 64
ARMS = {"file": ("fixed", "repeat"), "tcp": ("one-shot", "multishot")}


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
            row.get(name)
            for name in (
                "attempt_ns",
                "accept_ns",
                "reject_ns",
                "expire_ns",
                "failed_ns",
                "delivery_ns",
            )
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
    return entries[0]["ns"]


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


def file_delays(result):
    """Reconcile FILE stage boundaries and describe the observed intervals."""
    offers = result["offers"]
    stages = result["file_stages"]
    if len(stages) != len(offers) or result["trace_losses"] != 0:
        raise ValueError("incomplete FILE capture")
    all_records = defaultdict(list)
    for row in result["runtime_trace"]:
        if not 0 <= row["id"] < len(offers):
            raise ValueError("unknown FILE stage offer")
        all_records[row["id"]].append(row)
    samples = defaultdict(list)
    runtime_id = 0
    successes = 0
    for offer, stage in zip(offers, stages, strict=True):
        job_id = offer["id"]
        rows = all_records[job_id]
        if stage["id"] != job_id:
            raise ValueError("FILE stage ID mismatch")
        if "start_ns" not in stage:
            if rows:
                raise ValueError("FILE runtime trace for an offer never started")
            continue
        runtime_id += 1
        if {row["runtime_offer"] for row in rows} != {runtime_id}:
            raise ValueError("FILE runtime offer ID mismatch")
        started = single(rows, "offered")
        if (
            not offer["attempt_ns"]
            <= stage["start_ns"]
            <= started
            <= stage["callback_ns"]
        ):
            raise ValueError("invalid FILE start or callback")
        samples["mailbox_to_sender_start_ns"].append(
            stage["start_ns"] - offer["attempt_ns"]
        )
        if "reject_ns" in offer:
            if not started <= single(rows, "rejected") <= offer["reject_ns"]:
                raise ValueError("invalid FILE runtime rejection")
            continue
        accepted = single(rows, "accepted")
        cleanup_end = single(rows, "node_terminal", "close")
        references_released = single(rows, "memory_released")
        dispatched_delivery = single(rows, "receiver_delivered")
        callback = stage["callback_ns"]
        if not (
            started
            <= accepted
            == offer["accept_ns"]
            <= cleanup_end
            <= references_released
            <= dispatched_delivery
            <= callback
            <= stage["descriptor_closed_observed_ns"]
        ):
            raise ValueError(
                "invalid FILE acceptance, cleanup, reference release or delivery"
            )
        samples["receiving_callback_after_delivery_event_ns"].append(
            callback - dispatched_delivery
        )
        if "delivery_ns" not in offer:
            continue
        successes += 1
        if not (
            offer["delivery_ns"]
            == callback
            <= stage["output_return_ns"]
            <= stage["readback_ns"]
            and stage["readback_verified"] is True
            and stage["confirmed_read_bytes"] == offer["confirmed_bytes"] == 4096
        ):
            raise ValueError(
                "FILE successful result did not match readback or lease retirement"
            )
        previous = accepted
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
    if result["verified_writes"] != successes:
        raise ValueError("FILE verified count disagrees with ledger")
    return {name: describe(values) for name, values in samples.items()}


def tcp_delays(result):
    """Keep local send return, product chunk receipt and lease return distinct."""
    send, next_wait, leases = [], [], []
    for row in result["offers"]:
        if "attempt_ns" not in row:
            continue
        returned = row.get("accept_ns", row.get("reject_ns"))
        start = row["send_start_ns"]
        if not row["attempt_ns"] <= start <= returned:
            raise ValueError("invalid TCP send invocation interval")
        if "delivery_ns" in row and row["delivery_ns"] < start:
            raise ValueError("TCP frame arrived before send invocation")
        send.append(returned - start)
    if not (
        result["half_close_start_ns"]
        <= result["eof_ns"]
        <= result["sticky_eof_ns"]
        <= result["stream_close_start_ns"]
        <= result["stream_close_callback_ns"]
        <= result["context_retired_ns"]
    ):
        raise ValueError("invalid TCP EOF or close ordering")
    for index, chunk in enumerate(result["chunks"]):
        begin, delivered, returned = (
            chunk[key] for key in ("next_start_ns", "delivered_ns", "lease_return_ns")
        )
        if not (
            chunk["id"] == index
            and begin <= delivered <= returned
            and ((returned >= result["context_retired_ns"]) == (index == 0))
        ):
            raise ValueError("invalid TCP chunk or lease ordering")
        next_wait.append(delivered - begin)
        leases.append(returned - delivered)
    return {
        "nonblocking_send_invocation_ns": describe(send),
        "next_to_chunk_delivery_ns": describe(next_wait),
        "chunk_lease_held_ns": describe(leases),
    }


def replay(trace_bytes, binary, arm, cpu):
    trace = read_json(trace_bytes)
    validate_ledger(trace)
    if arm not in ARMS[trace["kind"]]:
        raise ValueError("arm is not valid for this workload")
    offers = trace["offers"]
    schedule = (
        "\n".join(
            [f"{trace['window_ns']} {trace['seed']} {len(offers)}"]
            + ["{id} {offer_ns} {deadline_ns}".format_map(offer) for offer in offers]
        )
        + "\n"
    )
    capture = subprocess.run(
        [str(binary.resolve()), trace["kind"], arm, str(cpu)],
        input=schedule,
        text=True,
        stdout=subprocess.PIPE,
        timeout=15,
        check=True,
    )
    result = read_json(capture.stdout)
    if (
        result["workload"] != trace["kind"]
        or result["arm"] != arm
        or result["cpu"] != cpu
    ):
        raise ValueError("binary reported the wrong workload, CPU or arm")
    summary = reconcile(trace, result["offers"])
    for row in result["offers"]:
        if "attempt_ns" in row and not any(
            name in row
            for name in ("delivery_ns", "failed_ns", "expire_ns", "reject_ns")
        ):
            raise ValueError(
                f"attempted offer {row['id']} has no terminal observation after drain"
            )
    return result | {
        "ledger_sha256": hashlib.sha256(trace_bytes).hexdigest(),
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "summary": summary,
        "stage_delays": file_delays(result)
        if trace["kind"] == "file"
        else tcp_delays(result),
    }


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
    args = parser.parse_args()
    try:
        if args.command == "generate":
            result = generate(
                args.kind, **{name: getattr(args, name) for name in defaults}
            )
        else:
            result = replay(args.trace.read_bytes(), args.binary, args.arm, args.cpu)
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        parser.error(str(error))
    print(json.dumps(result, separators=(",", ":"), allow_nan=False))


if __name__ == "__main__":
    main()
