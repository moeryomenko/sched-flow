"""Generate, drive and reconcile bounded native CPU development fixtures."""

import argparse
import hashlib
import json
import os
import random
import subprocess
import sys
from pathlib import Path

# These are the scan evaluator's shared JSON and cutoff accounting rules.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from evaluate import CONTENDED, FRONTIER_EXHAUSTED, describe, read_json, summarize


SPLIT = "native-cpu-dev"
MAX_WINDOW_NS = 250_000_000
MAX_OFFERS = 256
MAX_ELEMENTS = 1 << 25
SYS_CPU = Path("/sys/devices/system/cpu")
DEFAULTS = {
    "seed": 29,
    "count": 8,
    "spacing_ns": 8_000_000,
    "window_ns": 80_000_000,
    "deadline_ns": 4_000_000,
    "table_elements": 4096,
    "chains": 8,
    "hops": 64,
}


class Unsupported(ValueError):
    """A requested mode cannot be established on this deployment."""


def check(condition, message):
    if not condition:
        raise ValueError(message)


def classes(workload):
    return {"chase": ("ves",), "mixed": ("ts", "ves")}[workload]


def validate_ledger(trace):
    check(
        trace["split"] == SPLIT
        and type(trace["version"]) is int
        and trace["version"] == 1,
        "wrong development ledger",
    )
    kinds = classes(trace["workload"])
    size, chains, hops, seed, window = (
        trace[key] for key in ("table_elements", "chains", "hops", "seed", "window_ns")
    )
    check(
        all(type(value) is int for value in (size, chains, hops, seed, window))
        and 2 <= size <= MAX_ELEMENTS
        and 1 <= chains <= 8
        and 1 <= hops <= 64
        and 0 <= seed < 2**32
        and 0 < window <= MAX_WINDOW_NS
        and isinstance(trace["offers"], list)
        and len(kinds) <= len(trace["offers"]) <= MAX_OFFERS,
        "invalid fixture bounds",
    )
    previous = 0
    for index, offer in enumerate(trace["offers"]):
        begin, deadline = offer["offer_ns"], offer["deadline_ns"]
        check(
            type(offer["id"]) is int
            and offer["id"] == index
            and offer["kind"] == kinds[index % len(kinds)]
            and type(begin) is int
            and type(deadline) is int
            and previous <= begin < window
            and 0 < deadline - begin <= MAX_WINDOW_NS
            and isinstance(offer["positions"], list)
            and len(offer["positions"]) == chains
            and all(type(pos) is int and 0 <= pos < size for pos in offer["positions"]),
            f"invalid independent offer {index}",
        )
        previous = begin


def generate(args):
    check(0 < args.count <= MAX_OFFERS, "invalid offer count")
    check(2 <= args.table_elements <= MAX_ELEMENTS, "invalid table size")
    check(1 <= args.chains <= 8 and 0 <= args.spacing_ns, "invalid fixture geometry")
    rng = random.Random(args.seed)
    kinds = classes(args.workload)
    trace = {
        "version": 1,
        "split": SPLIT,
        **{
            key: getattr(args, key)
            for key in (
                "workload",
                "window_ns",
                "table_elements",
                "chains",
                "hops",
                "seed",
            )
        },
        "offers": [
            {
                "id": index,
                "offer_ns": index * args.spacing_ns,
                "deadline_ns": index * args.spacing_ns + args.deadline_ns,
                "kind": kinds[index % len(kinds)],
                "positions": [
                    rng.randrange(args.table_elements) for _ in range(args.chains)
                ],
            }
            for index in range(args.count)
        ],
    }
    validate_ledger(trace)
    return trace


def cpu_list(text):
    result = set()
    for part in text.strip().split(","):
        limits = part.split("-")
        first, last = int(limits[0]), int(limits[-1])
        check(0 <= first <= last <= 1_048_575, "invalid Linux CPU list")
        result.update(range(first, last + 1))
    return result


def topology(cpu, producer, sibling, paired):
    def read(path):
        return (SYS_CPU / path).read_text().strip()

    def core(number):
        directory = Path(f"cpu{number}/topology")
        return {
            "siblings": sorted(cpu_list(read(directory / "thread_siblings_list"))),
            "package": int(read(directory / "physical_package_id")),
            "core": int(read(directory / "core_id")),
        }

    try:
        online = cpu_list(read("online"))
        allowed = os.sched_getaffinity(0) & online
        if not allowed:
            raise Unsupported("no effective online CPUs")
        cpu = min(allowed) if cpu is None else cpu
        if cpu not in allowed:
            raise Unsupported("foreground CPU not allowed and online")
        primary = core(cpu)
        siblings = set(primary["siblings"])
        if cpu not in siblings:
            raise Unsupported("foreground CPU absent from its core topology")
        other_cores = allowed - siblings
        producer = min(other_cores, default=None) if producer is None else producer
        if producer not in other_cores:
            raise Unsupported("producer requires an allowed separate physical core")
        producer_core = core(producer)
        if producer_core == primary or cpu in producer_core["siblings"]:
            raise Unsupported("producer topology does not establish a separate core")
        sibling_core = None
        if paired:
            choices = (allowed & siblings) - {cpu}
            sibling = min(choices, default=None) if sibling is None else sibling
            if sibling not in choices or (sibling_core := core(sibling)) != primary:
                raise Unsupported(
                    "requested peer is not an allowed physical-core sibling"
                )
        elif sibling is not None:
            raise Unsupported("a sibling CPU requires parked or sibling-ts mode")
        caches = []
        for directory in sorted((SYS_CPU / f"cpu{cpu}/cache").glob("index*")):
            if read(directory / "type") in {"Data", "Unified"}:
                size = read(directory / "size")
                multiplier = {"K": 1024, "M": 1024**2}.get(size[-1], 1)
                caches.append(
                    {
                        "level": int(read(directory / "level")),
                        "bytes": int(size[:-1] if multiplier != 1 else size)
                        * multiplier,
                        "line_bytes": int(read(directory / "coherency_line_size")),
                        "shared_cpus": sorted(
                            cpu_list(read(directory / "shared_cpu_list"))
                        ),
                    }
                )
        if not caches:
            raise Unsupported("foreground last-level cache topology unavailable")
        llc = max(caches, key=lambda cache: cache["level"])
        if cpu not in llc["shared_cpus"] or llc["bytes"] <= 0 or llc["line_bytes"] <= 0:
            raise Unsupported("invalid foreground last-level cache topology")
    except (OSError, AttributeError) as error:
        raise Unsupported(f"Linux CPU topology unavailable: {error}") from error
    return {
        "online_cpus": sorted(online),
        "effective_cpus": sorted(allowed),
        "foreground_cpu": cpu,
        "producer_cpu": producer,
        "sibling_cpu": sibling,
        "foreground_core": primary,
        "producer_core": producer_core,
        "sibling_core": sibling_core,
        "llc": llc,
    }


def replay(args, trace):
    if args.load in ("throughput", "integrated-smt") or args.admission == "adaptive":
        raise Unsupported(
            "this fixture has no certified integrated SMT or adaptive mode"
        )
    if args.prefetch == "next" and trace["hops"] < 2:
        raise Unsupported("one-hop probes have no next hop to prefetch")
    placement = topology(
        args.cpu,
        args.producer_cpu,
        args.sibling_cpu,
        args.load in ("parked", "sibling-ts"),
    )
    llc = placement["llc"]
    actual_size = (
        "fits-llc" if trace["table_elements"] * 4 <= llc["bytes"] else "exceeds-llc"
    )
    if args.size != actual_size:
        raise Unsupported(f"table class is {actual_size}; requested {args.size}")
    check(
        0 <= args.pause_cpu_until_ns <= trace["window_ns"] + 10_000_000,
        "CPU pause exceeds the bounded fixture",
    )
    count = len(trace["offers"])
    hold = args.hold_after if args.hold_after is not None else count
    check(0 <= hold <= count, "invalid offer hold boundary")
    rows = [
        " ".join(
            str(trace[key])
            for key in ("window_ns", "seed", "table_elements", "chains", "hops")
        )
        + f" {count} {hold} {args.pause_cpu_until_ns}"
    ]
    for offer in trace["offers"]:
        rows.append(
            f"{offer['id']} {offer['offer_ns']} {offer['kind']} "
            + " ".join(map(str, offer["positions"]))
        )
    capture = subprocess.run(
        [
            str(args.binary.resolve()),
            str(placement["foreground_cpu"]),
            str(placement["producer_cpu"]),
            str(
                placement["sibling_cpu"] if placement["sibling_cpu"] is not None else -1
            ),
            args.admission,
            args.prefetch,
            args.cache,
            args.load,
            str(llc["line_bytes"]),
        ],
        input="\n".join(rows) + "\n",
        text=True,
        capture_output=True,
        timeout=25,
    )
    if capture.returncode == 2:
        raise Unsupported(capture.stderr.strip())
    check(capture.returncode == 0, f"native replay failed: {capture.stderr.strip()}")
    result = read_json(capture.stdout)
    check(
        placement
        == topology(
            args.cpu,
            args.producer_cpu,
            args.sibling_cpu,
            args.load in ("parked", "sibling-ts"),
        ),
        "configured CPU topology changed during replay",
    )
    result["topology"] = placement
    result["controls"] = {
        "hold_after": hold,
        "pause_cpu_until_ns": args.pause_cpu_until_ns,
        "size": actual_size,
    }
    return result


TIMESTAMPS = {
    "submit_ns",
    "decision_ns",
    "accept_ns",
    "reject_ns",
    "ready_ns",
    "start_ns",
    "end_ns",
    "terminal_ns",
    "release_ns",
    "delivery_ns",
    "finish_ns",
}


def reconcile(trace, run):
    validate_ledger(trace)
    check(run["accounting"] == "native-cpu-v1", "unknown CPU receipt format")
    offers = trace["offers"]
    cutoff = trace["window_ns"]
    epochs = run["events"]
    by_id = {}
    for event in epochs:
        index = event["id"]
        check(
            type(index) is int and 0 <= index < len(offers) and index not in by_id,
            f"duplicate or unknown disposition: {index}",
        )
        by_id[index] = event
    check(len(by_id) == len(offers), "missing authoritative offer dispositions")
    losses = run["lost_records"]
    lane_losses = run["trace_losses"]
    check(
        type(losses) is int
        and lane_losses.keys() == {"submission", "io", "cpu"}
        and all(type(value) is int and value >= 0 for value in lane_losses.values())
        and losses == sum(lane_losses.values()),
        "invalid runtime trace loss counters",
    )
    modes = run["modes"]
    check(
        modes["admission"] in ("observe", "fixed")
        and modes["prefetch"] in ("demand", "next")
        and (modes["prefetch"] != "next" or trace["hops"] >= 2)
        and modes["cache"] in ("cold", "warm")
        and modes["load"] in ("none", "parked", "sibling-ts")
        and modes["isa"] == "avx2"
        and modes["numerical"] == "split",
        "invalid or unexercised CPU mode",
    )
    timing = run["placement"]
    topology_info = run["topology"]
    size_class = (
        "fits-llc"
        if trace["table_elements"] * 4 <= topology_info["llc"]["bytes"]
        else "exceeds-llc"
    )
    check(run["controls"]["size"] == size_class, "table size classification mismatch")
    roles = (
        ("foreground", "producer")
        if modes["load"] == "none"
        else (
            "foreground",
            "producer",
            "sibling",
        )
    )
    check(timing.keys() == set(roles), "placement role mismatch")
    check(
        run["threads"]
        == {
            "runtime_owned": 0,
            "foreground": 1,
            "producer": 1,
            "external_sibling": int("sibling" in roles),
        },
        "caller-driven thread count mismatch",
    )
    primary = topology_info["foreground_core"]
    producer = topology_info["producer_core"]
    cpu = topology_info["foreground_cpu"]
    source = topology_info["producer_cpu"]
    peer = topology_info["sibling_cpu"]
    check(
        cpu in primary["siblings"]
        and source in producer["siblings"]
        and not set(primary["siblings"]) & set(producer["siblings"])
        and (primary["package"], primary["core"])
        != (producer["package"], producer["core"])
        and (
            (peer is None and topology_info["sibling_core"] is None)
            if modes["load"] == "none"
            else peer != cpu
            and peer in primary["siblings"]
            and topology_info["sibling_core"] == primary
        ),
        "invalid physical-core or SMT sibling receipt",
    )
    for role, samples in timing.items():
        cpu = topology_info[f"{role}_cpu"]
        check(
            cpu in topology_info["effective_cpus"]
            and cpu in topology_info["online_cpus"]
            and samples["initial_cpu"] == cpu == samples["final_cpu"]
            and samples["affinity_verified"] is True
            and samples["observed_migrations"] == 0
            and samples["samples"] >= 2,
            f"unverified {role} placement or observed migration",
        )
    counts = dict.fromkeys(("offered", "accepted", "rejected", "delivered"), 0)
    segments_seen = []
    previous_decision = 0
    last_callback = None
    unsubmitted = False
    rounds = min(8, trace["hops"])
    expected_segments = (trace["hops"] + rounds - 1) // rounds
    evidence_missing = False
    pause = run["controls"]["pause_cpu_until_ns"]
    check(
        type(pause) is int
        and 0 <= pause <= cutoff + 10_000_000
        and type(run["controls"]["hold_after"]) is int
        and 0 <= run["controls"]["hold_after"] <= len(offers),
        "invalid bound on deliberate delay or omission",
    )
    for offer in offers:
        index = offer["id"]
        event = by_id[index]
        status = event["status"]
        present = event.keys() & TIMESTAMPS
        check(
            event["kind"] == offer["kind"]
            and all(type(event[key]) is int and event[key] >= 0 for key in present),
            f"invalid class or timestamp for offer {index}",
        )
        if status == "unsubmitted":
            check(event.keys() == {"id", "kind", "status"}, f"phantom work for {index}")
            unsubmitted = True
            continue
        submit, decision = event["submit_ns"], event["decision_ns"]
        check(
            not unsubmitted
            and index < run["controls"]["hold_after"]
            and max(previous_decision, offer["offer_ns"]) <= submit < cutoff
            and submit <= decision,
            f"invalid submission order for offer {index}",
        )
        previous_decision = decision
        counts["offered"] += 1
        if status == "rejected":
            counts["rejected"] += 1
            check(
                type(event["rejection_code"]) is int
                and event["rejection_code"] in (CONTENDED, FRONTIER_EXHAUSTED)
                and present <= {"submit_ns", "decision_ns", "reject_ns"}
                and submit <= event.get("reject_ns", submit) <= decision
                and "segments" not in event
                and "actual" not in event
                and "expected" not in event,
                f"invalid rejection for offer {index}",
            )
            if event["rejection_code"] == FRONTIER_EXHAUSTED:
                check(
                    last_callback is not None,
                    f"no possible active frontier for {index}",
                )
            evidence_missing |= "reject_ns" not in present
            continue
        check(
            status == "completed" and "reject_ns" not in present,
            f"invalid outcome {index}",
        )
        counts["accepted"] += 1
        counts["delivered"] += 1
        check(
            event["actual"] == event["expected"]
            and len(event["actual"]) == trace["chains"]
            and all(
                type(value) is int and 0 <= value < trace["table_elements"]
                for value in event["actual"]
            ),
            f"wrong endpoint evidence for offer {index}",
        )
        chain = [
            event[key]
            for key in (
                "submit_ns",
                "accept_ns",
                "ready_ns",
                "start_ns",
                "end_ns",
                "terminal_ns",
                "release_ns",
                "delivery_ns",
                "finish_ns",
            )
            if key in event
        ]
        check(
            chain == sorted(chain)
            and event.get("accept_ns", submit) <= decision
            and "finish_ns" in present
            and "rejection_code" not in event,
            f"invalid lifecycle for offer {index}",
        )
        if last_callback is not None:
            check(
                last_callback <= min(decision, *chain[1:]),
                f"acceptance while the prior single managed frontier is live: {index}",
            )
        last_callback = event["finish_ns"]
        segments = event["segments"]
        is_vector = offer["kind"] == "ves"
        check(
            (
                "task_permit_sampled" not in event
                if is_vector
                else event["task_permit_sampled"] is True
            ),
            f"missing runtime permit sample for TS offer {index}",
        )
        expected_count = expected_segments if is_vector else 1
        check(len(segments) <= expected_count, f"unexpected segments for {index}")
        evidence_missing |= len(chain) != 9 or len(segments) != expected_count
        for segment in segments:
            eligible, dispatch, start, end = (
                segment.get(key)
                for key in ("eligible_ns", "dispatch_ns", "start_ns", "end_ns")
            )
            observed = [
                value for value in (eligible, dispatch, start, end) if value is not None
            ]
            check(
                all(type(value) is int for value in observed)
                and (start is None or start >= pause)
                and [event.get("ready_ns", submit), *observed, event["finish_ns"]]
                == sorted(
                    [event.get("ready_ns", submit), *observed, event["finish_ns"]]
                ),
                f"out-of-order segment timestamps for {index}",
            )
            evidence_missing |= len(observed) != 4
            if start is not None and end is not None:
                segments_seen.append((start, end))
            if dispatch is not None:
                # The admission charge is the segment's modeled upper bound;
                # it is not the measured number of prefetches or DRAM accesses.
                units = rounds * 8 if is_vector else 0
                check(
                    segment["irregular"] == units
                    and segment["prefetch"]
                    == (units if modes["prefetch"] == "next" else 0),
                    f"dispatch did not exercise the requested probe mode for {index}",
                )
        if len(segments) == expected_count and not losses:
            check(
                event["start_ns"] == segments[0]["start_ns"]
                and event["end_ns"] == segments[-1]["end_ns"],
                f"stage and segment evidence do not agree for {index}",
            )
    check(not evidence_missing or losses, "unexplained missing runtime timestamps")
    ordered = sorted(segments_seen)
    check(
        all(left[1] <= right[0] for left, right in zip(ordered, ordered[1:])),
        "overlapping execution under a single managed CPU permit",
    )
    check(counts == run["runtime_counts"], "offers do not match exact runtime counters")
    work = run["work"]
    check(
        work["cycle_edges_verified"] == trace["table_elements"]
        and work["table_bytes"] == trace["table_elements"] * 4
        and work["hops_per_chain"] == trace["hops"]
        and work["chains_per_offer"] == trace["chains"]
        and type(work["graph_hash_u64"]) is int
        and 0 <= work["graph_hash_u64"] < 2**64,
        "work receipt does not match the ledger",
    )
    permits = run["permits"]
    check(
        permits["managed_limit"] == 1
        and permits["managed_sampled_peak"] <= 1
        and permits["managed_after_drain"] == 0
        and permits["external_limit"] == int(modes["load"] == "sibling-ts"),
        "permit envelope mismatch",
    )
    profile = run["runtime_profile"]
    fixed = modes["admission"] == "fixed"
    startup = (
        [amount * 1_000_000_000 for amount in (514, 257, 64, 64)] if fixed else [0] * 4
    )
    final = profile["final_root_credits"]
    check(
        profile["fixed"] is fixed
        and profile["root_rate"] == ([1_000_000] * 4 if fixed else None)
        and profile["root_burst"] == ([514, 257, 64, 64] if fixed else None)
        and profile["startup_root_credits"] == startup
        and len(final) == len(startup)
        and all(
            type(value) is int and 0 <= value <= burst
            for value, burst in zip(final, startup)
        ),
        "runtime profile does not match the requested mode",
    )
    reason = "runtime stage trace lost records" if losses else None
    sibling_segments = None
    if modes["load"] != "none":
        sibling = run["sibling"]
        covered = sum(
            sibling["start_ns"] <= start <= end <= sibling["end_ns"]
            for start, end in ordered
        )
        sibling_segments = {"covered": covered, "observed": len(ordered)}
        check(
            sibling["cpu_ns"] >= 0 and sibling["end_ns"] > sibling["start_ns"],
            "invalid sibling interval",
        )
        if modes["load"] == "sibling-ts":
            exercised = (
                covered > 0
                and covered == len(ordered)
                and sibling["checked_hops"] > 0
                and 5 * sibling["cpu_ns"]
                >= 4 * (sibling["end_ns"] - sibling["start_ns"])
            )
        else:
            exercised = (
                covered > 0
                and covered == len(ordered)
                and sibling["checked_hops"] == 0
                and 20 * sibling["cpu_ns"] <= sibling["end_ns"] - sibling["start_ns"]
            )
        if not exercised and not reason:
            reason = "requested sibling condition not observed"

    def summary(class_offers, class_events):
        counts = summarize(class_offers, class_events, cutoff, authoritative=True)
        # The shared evaluator's service uses first start to final end. Keep
        # that stage span distinct from actual per-segment execution time.
        counts["stage_elapsed_ns"] = counts.pop("service_ns")
        counts["segment_execution_sum_ns"] = describe(
            [
                sum(
                    segment["end_ns"] - segment["start_ns"]
                    for segment in event["segments"]
                )
                for event in class_events
                if not losses and event.get("finish_ns", cutoff + 1) <= cutoff
            ]
        )
        return counts

    by_class = {
        kind: summary(
            [offer for offer in offers if offer["kind"] == kind],
            [event for event in epochs if event["kind"] == kind],
        )
        for kind in classes(trace["workload"])
    }
    if not reason and any(
        not any(
            event["kind"] == kind and event["status"] == "completed" for event in epochs
        )
        for kind in by_class
    ):
        reason = "at least one declared class did no work"
    overall = summary(offers, epochs)
    lags = sum(
        by_id[offer["id"]]["submit_ns"] - offer["offer_ns"] > 250_000
        for offer in offers
        if "submit_ns" in by_id[offer["id"]]
    )
    return {
        "status": "inconclusive" if reason else "development",
        **({"reason": reason} if reason else {}),
        "capture_gate_pass": not reason
        and losses == 0
        and overall["never_submitted"] == 0
        and lags * 100 <= overall["submitted"],
        "overall": overall,
        "by_class": by_class,
        "sibling_segments": sibling_segments,
    }


def compare(trace, left, right):
    left_summary, right_summary = (reconcile(trace, run) for run in (left, right))
    check(
        left_summary["status"] == right_summary["status"] == "development",
        "unexercised mode cannot be compared",
    )
    check(
        left["topology"] == right["topology"]
        and left["controls"] == right["controls"]
        and left["work"] == right["work"],
        "arms do not share fixture work, topology and controls",
    )
    changed = [
        key for key, mode in left["modes"].items() if right["modes"][key] != mode
    ]
    check(len(changed) == 1, "change exactly one explicit mode between arms")

    def completed(run):
        return {
            event["id"]: event["actual"]
            for event in run["events"]
            if event["status"] == "completed"
        }

    def at_cutoff(run):
        return {
            event["id"]: event["actual"]
            for event in run["events"]
            if event["status"] == "completed"
            and event["finish_ns"] <= trace["window_ns"]
        }

    return {
        "status": "development",
        "changed_mode": changed[0],
        "equal_cutoff_completed_work": at_cutoff(left) == at_cutoff(right),
        "equal_completed_work": completed(left) == completed(right),
        "both_capture_gates_pass": (
            left_summary["capture_gate_pass"] and right_summary["capture_gate_pass"]
        ),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    generate_parser = commands.add_parser("generate")
    generate_parser.add_argument(
        "--workload", choices=("chase", "mixed"), default="chase"
    )
    for key, value in DEFAULTS.items():
        generate_parser.add_argument(
            "--" + key.replace("_", "-"), type=int, default=value
        )
    replay_parser = commands.add_parser("replay")
    replay_parser.add_argument("trace", type=Path)
    replay_parser.add_argument("binary", type=Path)
    for role in ("cpu", "producer-cpu", "sibling-cpu", "hold-after"):
        replay_parser.add_argument("--" + role, type=int)
    replay_parser.add_argument("--pause-cpu-until-ns", type=int, default=0)
    replay_parser.add_argument(
        "--load",
        choices=("none", "parked", "sibling-ts", "throughput", "integrated-smt"),
        default="none",
    )
    replay_parser.add_argument(
        "--admission", choices=("observe", "fixed", "adaptive"), default="observe"
    )
    replay_parser.add_argument(
        "--prefetch", choices=("demand", "next"), default="demand"
    )
    replay_parser.add_argument("--cache", choices=("cold", "warm"), default="warm")
    replay_parser.add_argument(
        "--size", choices=("fits-llc", "exceeds-llc"), default="fits-llc"
    )
    check_parser = commands.add_parser("check")
    check_parser.add_argument("trace", type=Path)
    check_parser.add_argument("run", type=Path)
    compare_parser = commands.add_parser("compare")
    compare_parser.add_argument("trace", type=Path)
    compare_parser.add_argument("left", type=Path)
    compare_parser.add_argument("right", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "generate":
            result = generate(args)
        else:
            trace_bytes = args.trace.read_bytes()
            trace = read_json(trace_bytes)
            validate_ledger(trace)
            digest = hashlib.sha256(trace_bytes).hexdigest()

            def read_run(path):
                run = read_json(path.read_bytes())
                check(run["trace_sha256"] == digest, "receipt uses a different ledger")
                return run

            if args.command == "replay":
                result = replay(args, trace)
                result["trace_sha256"] = digest
                result.update(reconcile(trace, result))
            elif args.command == "check":
                result = reconcile(trace, read_run(args.run))
            else:
                result = compare(trace, read_run(args.left), read_run(args.right))
    except Unsupported as error:
        print(json.dumps({"status": "unsupported", "reason": str(error)}))
        return 2
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        parser.error(str(error))
    print(json.dumps(result, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
