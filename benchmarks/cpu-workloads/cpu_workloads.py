"""Generate, drive and reconcile bounded native CPU development fixtures."""

import argparse
import hashlib
import json
import os
import random
import struct
import subprocess
import sys
from array import array
from functools import lru_cache
from pathlib import Path

# These are the scan evaluator's shared JSON and cutoff accounting rules.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from evaluate import (
    CONTENDED,
    FRONTIER_EXHAUSTED,
    NATIVE_SIGNED_MAX,
    describe,
    read_json,
    summarize,
)


SPLIT = "native-cpu-dev"
MAX_WINDOW_NS = 250_000_000
MAX_OFFERS = 256
MAX_ELEMENTS = 1 << 25
AFFINE_ELEMENTS = 4096
AFFINE_WORDS = tuple(
    struct.unpack("=I", struct.pack("=f", value))[0] for value in range(1024)
)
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
    return {
        "ts": ("ts",),
        "chase": ("ves",),
        "mixed": ("ts", "ves"),
        "affine-chase": ("affine", "ves", "background"),
    }[workload]


def input_bytes(trace):
    return trace["table_elements"] * (8 if trace["workload"] == "affine-chase" else 4)


def class_order(kinds, count, seed):
    if seed is None:
        return [kinds[index % len(kinds)] for index in range(count)]
    check(type(seed) is int and 0 <= seed < 2**32, "invalid mix seed")
    rng = random.Random(seed)
    order = []
    for _ in range(0, count, len(kinds)):
        group = list(kinds)
        rng.shuffle(group)
        order.extend(group)
    return order[:count]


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
        and (trace["workload"] != "affine-chase" or size >= AFFINE_ELEMENTS)
        and 1 <= chains <= 8
        and 1 <= hops <= 64
        and 0 <= seed < 2**32
        and 0 < window <= MAX_WINDOW_NS
        and isinstance(trace["offers"], list)
        and len(kinds) <= len(trace["offers"]) <= MAX_OFFERS,
        "invalid fixture bounds",
    )
    previous = 0
    order = class_order(kinds, len(trace["offers"]), trace.get("mix_seed"))
    for index, (offer, kind) in enumerate(zip(trace["offers"], order, strict=True)):
        begin, deadline = offer["offer_ns"], offer["deadline_ns"]
        check(
            type(offer["id"]) is int
            and offer["id"] == index
            and offer["kind"] == kind
            and type(begin) is int
            and type(deadline) is int
            and previous <= begin < window
            and 0 < deadline - begin <= MAX_WINDOW_NS
            and isinstance(offer["positions"], list)
            and len(offer["positions"]) == chains
            and all(type(pos) is int and 0 <= pos < size for pos in offer["positions"]),
            f"invalid independent offer {index}",
        )
        if offer["kind"] == "affine":
            check(
                offer["positions"][0] <= size - AFFINE_ELEMENTS, "invalid affine window"
            )
        previous = begin


def generate(args):
    check(0 < args.count <= MAX_OFFERS, "invalid offer count")
    check(2 <= args.table_elements <= MAX_ELEMENTS, "invalid table size")
    check(1 <= args.chains <= 8 and 0 <= args.spacing_ns, "invalid fixture geometry")
    rng = random.Random(args.seed)
    kinds = classes(args.workload)
    mix_seed = getattr(args, "mix_seed", None)
    order = class_order(kinds, args.count, mix_seed)
    if "affine" in kinds:
        check(args.table_elements >= AFFINE_ELEMENTS, "table too small for affine work")

    def positions(kind):
        bounds = [args.table_elements] * args.chains
        if kind == "affine":
            bounds[0] -= AFFINE_ELEMENTS - 1
        return [rng.randrange(bound) for bound in bounds]

    trace = {
        "version": 1,
        "split": SPLIT,
        **({"mix_seed": mix_seed} if mix_seed is not None else {}),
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
                "kind": kind,
                "positions": positions(kind),
            }
            for index, kind in enumerate(order)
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
    if args.prefetch != "demand" and trace["hops"] < 2:
        raise Unsupported("one-hop probes have no next hop to prefetch")
    placement = topology(
        args.cpu,
        args.producer_cpu,
        args.sibling_cpu,
        args.load in ("parked", "sibling-ts"),
    )
    llc = placement["llc"]
    actual_size = "fits-llc" if input_bytes(trace) <= llc["bytes"] else "exceeds-llc"
    if (
        trace["workload"] == "affine-chase"
        and actual_size == "exceeds-llc"
        and trace["table_elements"] * 4 <= llc["bytes"]
    ):
        raise Unsupported("above-LLC mixed work requires each input to exceed LLC")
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
            *(["--input-witness"] if getattr(args, "input_witness", False) else []),
        ],
        input="\n".join(rows) + "\n",
        text=True,
        capture_output=True,
        timeout=25,
    )
    if (
        os.getenv("SCHED_FLOW_PRODUCER_DIAG") is not None
        or os.getenv("SCHED_FLOW_PRODUCER_CPU_SAMPLE") is not None
    ):
        sys.stderr.write(capture.stderr)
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


OFFER_FIELDS = {"id", "kind", "status"}
ATTEMPT_FIELDS = OFFER_FIELDS | {"submit_ns", "decision_ns"}
START_TRACE = {"accept_ns", "ready_ns"}
END_TRACE = {"terminal_ns", "release_ns", "delivery_ns"}
STAGE_BOUNDS = {"start_ns", "end_ns"}
SEGMENT_TRACE = ("eligible_ns", "dispatch_ns", "start_ns", "end_ns")
SEGMENT_FIELDS = {"irregular", "prefetch", *SEGMENT_TRACE}
CUTOFF_FIELDS = {
    "id",
    "status",
    "submit_ns",
    "decision_ns",
    "accept_ns",
    "reject_ns",
    "start_ns",
    "end_ns",
    "delivery_ns",
    "finish_ns",
}


def timestamps(event, fields, context):
    observed = [event[key] for key in fields if key in event]
    check(
        all(
            type(value) is int and 0 <= value <= NATIVE_SIGNED_MAX for value in observed
        ),
        f"invalid timestamp for {context}",
    )
    return observed


@lru_cache(maxsize=1)
def cycle_table(size, seed, line_bytes):
    """Rebuild the fixture permutation, using no second successor table."""
    order = array("I", range(size))
    for count in range(size, 1, -1):
        seed = (seed * 1664525 + 1013904223) & 0xFFFFFFFF
        swap = seed % count
        order[count - 1], order[swap] = order[swap], order[count - 1]

    graph_hash = 14695981039346656037
    prime_sum = 0
    stride_mask = line_bytes // 4 - 1  # Validated power-of-two line size.
    previous = order[-1]
    last_index = size - 1
    for vertex in order:
        graph_hash = ((graph_hash ^ vertex) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
        # The previous vertex points to this one, including the wraparound.
        if (previous & stride_mask) == 0:
            prime_sum += vertex
        if previous == last_index:
            prime_sum += vertex  # prepare_cache also reads table.back().
        previous = vertex
    return order, graph_hash, prime_sum


def cycle_reference(size, seed, line_bytes, hops, positions, *, per_offer_hops=None):
    order, graph_hash, prime_sum = cycle_table(size, seed, line_bytes)
    lengths = (hops,) * len(positions) if per_offer_hops is None else per_offer_hops
    endpoints = tuple(
        tuple(order[(position + length) % size] for position in starts)
        for starts, length in zip(positions, lengths, strict=True)
    )
    return graph_hash, prime_sum, endpoints


def validate_cache(trace, run):
    llc = run["topology"]["llc"]
    size = trace["table_elements"]
    line_bytes, capacity = llc["line_bytes"], llc["bytes"]
    check(
        type(line_bytes) is int
        and 4 <= line_bytes <= 1024
        and (line_bytes & (line_bytes - 1)) == 0
        and type(capacity) is int
        and capacity > 0
        and run["topology"]["foreground_cpu"] in llc["shared_cpus"],
        "invalid cache geometry for native preparation",
    )
    size_class = "fits-llc" if input_bytes(trace) <= capacity else "exceeds-llc"
    check(run["controls"]["size"] == size_class, "table size classification mismatch")
    mixed = trace["workload"] == "affine-chase"
    check(
        not mixed or size_class == "fits-llc" or size * 4 > capacity,
        "mixed inputs do not individually exceed LLC",
    )

    work = run["work"]
    dimensions = {
        "cycle_edges_verified": size,
        "table_bytes": size * 4,
        "hops_per_chain": trace["hops"],
        "chains_per_offer": trace["chains"],
    }
    check(
        all(
            type(work[key]) is int and work[key] == value
            for key, value in dimensions.items()
        ),
        "work receipt does not match the ledger",
    )
    prime = run["cache_preparation"]
    cold = run["modes"]["cache"] == "cold"
    check(
        isinstance(prime, dict)
        and prime.keys()
        == ({"prime_sum", "affine_prime_sum"} if mixed else {"prime_sum"})
        and type(prime["prime_sum"]) is int
        and prime["prime_sum"] >= 0
        and (not cold or prime["prime_sum"] == 0),
        "invalid cache preparation receipt",
    )
    if mixed:
        stride = line_bytes // 4
        rounds, tail = divmod((size - 1) // stride + 1, 1024 // stride)
        line_words = AFFINE_WORDS[trace["seed"] % stride :: stride]
        start = (trace["seed"] % 1024) // stride
        tail_words = (line_words[start:] + line_words[:start])[:tail]
        expected = (
            0
            if cold
            else (
                rounds * sum(line_words)
                + sum(tail_words)
                + AFFINE_WORDS[(size - 1 + trace["seed"]) % 1024]
            )
        )
        check(
            type(prime["affine_prime_sum"]) is int
            and prime["affine_prime_sum"] == expected,
            "affine cache preparation does not match the reference",
        )
    graph_hash, warm_prime, endpoints = cycle_reference(
        size,
        trace["seed"],
        line_bytes,
        trace["hops"],
        tuple(
            tuple(
                offer["positions"][:1]
                if offer["kind"] == "background"
                else offer["positions"]
            )
            for offer in trace["offers"]
        ),
        per_offer_hops=tuple(
            1 if offer["kind"] == "background" else trace["hops"]
            for offer in trace["offers"]
        ),
    )
    check(
        type(work["graph_hash_u64"]) is int and work["graph_hash_u64"] == graph_hash,
        "graph fingerprint does not match the ledger",
    )
    check(
        cold or prime["prime_sum"] == warm_prime,
        "warm prime sum does not match the graph",
    )
    return endpoints


def adaptive_prefetch_evidence(run, enabled, cutoff):
    profile = run.get("adaptive_prefetch")
    if not enabled:
        check("adaptive_prefetch" not in run, "unexpected adaptive prefetch evidence")
        return None
    expected = {
        "schema_version": 1,
        "window_ns": 10_000_000,
        "dwell_ns": 30_000_000,
        "trial_limit_ns": 70_000_000,
        "service_regression_ns": 2000,
        "service_improvement_ns": 2000,
        "queue_growth_ns": 100_000,
        "minimum_samples": 3,
    }
    check(
        isinstance(profile, dict)
        and profile.keys() == expected.keys() | {"observations"}
        and all(
            type(profile[key]) is int and profile[key] == value
            for key, value in expected.items()
        ),
        "adaptive prefetch profile differs from the declared controller",
    )
    observations = profile["observations"]
    check(
        isinstance(observations, list) and len(observations) <= 32,
        "invalid prefetch window count",
    )
    previous_windows, previous_time, previous_changes = 0, None, 0
    usable = 0
    for row in observations:
        check(isinstance(row, dict), "expected prefetch window observation")
        windows, when, samples, changes = (
            row.get(key) for key in ("windows", "observed_ns", "samples", "changes")
        )
        decision = row.get("last_decision")
        check(
            all(
                type(value) is int
                for value in (windows, when, samples, changes, decision)
            )
            and windows > previous_windows
            and when <= cutoff
            and (previous_time is None or when > previous_time)
            and previous_changes <= changes <= windows
            and decision >= 0
            and 0 <= samples <= 32
            and type(row.get("demand_only")) is bool
            and type(row.get("trial")) is bool,
            "invalid adaptive prefetch window",
        )
        for key in ("service_median_ns", "queue_median_ns"):
            median = row[key]
            check(
                (
                    median is None
                    if samples < expected["minimum_samples"]
                    else type(median) is int and median >= 0
                ),
                "adaptive prefetch sample median does not match window sufficiency",
            )
        usable += samples >= expected["minimum_samples"]
        previous_windows, previous_time, previous_changes = windows, when, changes
    return {
        "observed_windows": len(observations),
        "usable_windows": usable,
        "observed_policy_changes": previous_changes,
    }


def reconcile(trace, run, *, allow_adaptive_prefetch=False):
    validate_ledger(trace)
    check(run["accounting"] == "native-cpu-v1", "unknown CPU receipt format")
    offers = trace["offers"]
    cutoff = trace["window_ns"]
    epochs = run["events"]
    check(isinstance(epochs, list), "expected native disposition rows")
    by_id = {}
    for event in epochs:
        check(isinstance(event, dict), "expected a native disposition object")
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
        and isinstance(lane_losses, dict)
        and lane_losses.keys() == {"submission", "io", "cpu"}
        and all(type(value) is int and value >= 0 for value in lane_losses.values())
        and losses == sum(lane_losses.values()),
        "invalid runtime trace loss counters",
    )
    modes = run["modes"]
    prefetch_modes = (
        ("demand", "next", "adaptive-next")
        if allow_adaptive_prefetch
        else ("demand", "next")
    )
    check(
        isinstance(modes, dict)
        and modes.keys()
        == {"admission", "prefetch", "cache", "load", "isa", "numerical"}
        and modes["admission"] in ("observe", "fixed")
        and modes["prefetch"] in prefetch_modes
        and (modes["prefetch"] == "demand" or trace["hops"] >= 2)
        and modes["cache"] in ("cold", "warm")
        and modes["load"] in ("none", "parked", "sibling-ts")
        and modes["isa"] == "avx2"
        and modes["numerical"] == "split",
        "invalid or unexercised CPU mode",
    )
    adaptive = adaptive_prefetch_evidence(
        run, modes["prefetch"] == "adaptive-next", cutoff
    )
    adaptive_variants = {"next": 0, "demand": 0}
    timing = run["placement"]
    topology_info = run["topology"]
    endpoints = validate_cache(trace, run)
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
    missing = dict.fromkeys(lane_losses, 0)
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
        check(event["kind"] == offer["kind"], f"invalid class for offer {index}")
        if status == "unsubmitted":
            check(event.keys() == OFFER_FIELDS, f"phantom work for {index}")
            unsubmitted = True
            continue
        timestamps(event, ("submit_ns", "decision_ns"), index)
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
            timestamps(event, ("reject_ns",), index)
            check(
                type(event["rejection_code"]) is int
                and event["rejection_code"] in (CONTENDED, FRONTIER_EXHAUSTED)
                and event.keys() <= ATTEMPT_FIELDS | {"reject_ns", "rejection_code"}
                and submit <= event.get("reject_ns", submit) <= decision,
                f"invalid rejection for offer {index}",
            )
            if event["rejection_code"] == FRONTIER_EXHAUSTED:
                check(
                    last_callback is not None,
                    f"no possible active frontier for {index}",
                )
            missing["submission"] += "reject_ns" not in event
            continue
        is_vector = offer["kind"] != "ts"
        is_affine = offer["kind"] == "affine"
        is_background = offer["kind"] == "background"
        required = (
            ATTEMPT_FIELDS
            | {"finish_ns", "segments"}
            | ({"affine_sum"} if is_affine else {"actual", "expected"})
        )
        if not is_vector:
            required |= {"task_permit_sampled"}
        check(
            status == "completed"
            and required
            <= event.keys()
            <= required | START_TRACE | STAGE_BOUNDS | END_TRACE,
            f"invalid outcome {index}",
        )
        counts["accepted"] += 1
        counts["delivered"] += 1
        if is_affine:
            check(
                type(event["affine_sum"]) is int and event["affine_sum"] == 4_194_304,
                f"wrong affine output evidence for offer {index}",
            )
        else:
            check(
                all(
                    isinstance(values, list)
                    and all(type(value) is int for value in values)
                    and tuple(values) == endpoints[index]
                    for values in (event["actual"], event["expected"])
                ),
                f"wrong endpoint evidence for offer {index}",
            )
        chain = timestamps(
            event,
            (
                "submit_ns",
                "accept_ns",
                "ready_ns",
                "start_ns",
                "end_ns",
                "terminal_ns",
                "release_ns",
                "delivery_ns",
                "finish_ns",
            ),
            index,
        )
        check(
            chain == sorted(chain)
            and event.get("accept_ns", submit) <= decision
            and event.get("ready_ns", submit) <= decision
            and not (
                START_TRACE <= event.keys() and event["ready_ns"] != event["accept_ns"]
            ),
            f"invalid lifecycle for offer {index}",
        )
        if last_callback is not None:
            check(
                last_callback <= min(decision, *chain[1:]),
                f"acceptance while the prior single managed frontier is live: {index}",
            )
        last_callback = event["finish_ns"]
        segments = event["segments"]
        check(
            is_vector or event["task_permit_sampled"] is True,
            f"missing runtime permit sample for TS offer {index}",
        )
        expected_count = expected_segments if offer["kind"] == "ves" else 1
        check(
            isinstance(segments, list) and len(segments) <= expected_count,
            f"unexpected segments for {index}",
        )
        missing["submission"] += len(START_TRACE - event.keys())
        missing["io"] += len(END_TRACE - event.keys())
        # Losing eligibility can hide a segment from the native join entirely.
        missing["cpu"] += expected_count - len(segments)
        lower = event.get("ready_ns", event.get("accept_ns", submit))
        upper = event.get(
            "terminal_ns",
            event.get("release_ns", event.get("delivery_ns", event["finish_ns"])),
        )
        units = {"ts": 0, "ves": rounds * 8, "affine": 0, "background": 8}[
            offer["kind"]
        ]
        charge_fields = {"read_lines", "write_work"} if is_affine else set()
        used_variants = set()
        for segment_index, segment in enumerate(segments):
            check(
                isinstance(segment, dict)
                and {"irregular", "prefetch", "eligible_ns"} | charge_fields
                <= segment.keys()
                <= SEGMENT_FIELDS | charge_fields
                and (segment_index == len(segments) - 1 or "end_ns" in segment),
                f"invalid CPU segment for {index}",
            )
            observed = timestamps(segment, SEGMENT_TRACE, index)
            start, end = segment.get("start_ns"), segment.get("end_ns")
            check(
                observed[0] >= max(lower, pause)
                and [*observed, upper] == sorted([*observed, upper]),
                f"out-of-order segment timestamps for {index}",
            )
            lower = observed[-1]
            missing["cpu"] += len(SEGMENT_TRACE) - len(observed)
            if start is not None and end is not None:
                segments_seen.append((start, end))
            # Charges are zero if dispatch was lost; otherwise they describe
            # the modeled eight lanes, regardless of the actual chain count.
            charged = units if "dispatch_ns" in segment else 0
            prefetch_values = (
                (0, charged)
                if adaptive is not None and offer["kind"] == "ves"
                else (
                    (charged,)
                    if offer["kind"] == "ves" and modes["prefetch"] == "next"
                    else (0,)
                )
            )
            check(
                type(segment["irregular"]) is int
                and segment["irregular"] == charged
                and type(segment["prefetch"]) is int
                and segment["prefetch"] in prefetch_values,
                f"dispatch did not exercise the requested probe mode for {index}",
            )
            if adaptive is not None and offer["kind"] == "ves" and charged:
                used_variants.add("next" if segment["prefetch"] else "demand")
            if is_affine:
                check(
                    (segment["read_lines"], segment["write_work"])
                    == ((514, 257) if "dispatch_ns" in segment else (0, 0)),
                    f"invalid affine dispatch charge for {index}",
                )
        if adaptive is not None:
            check(len(used_variants) <= 1, "prefetch variant changed inside a probe")
            for variant in used_variants:
                adaptive_variants[variant] += 1
        check(
            event.get("start_ns") == (segments[0].get("start_ns") if segments else None)
            and event.get("end_ns")
            == (segments[-1].get("end_ns") if segments else None),
            f"stage and segment evidence do not agree for {index}",
        )
    check(
        all(missing[lane] <= count for lane, count in lane_losses.items()),
        "missing runtime timestamps exceed trace loss on their lane",
    )
    ordered = sorted(segments_seen)
    check(
        all(left[1] <= right[0] for left, right in zip(ordered, ordered[1:])),
        "overlapping execution under a single managed CPU permit",
    )
    check(
        counts == run["runtime_counts"]
        and all(type(value) is int for value in run["runtime_counts"].values()),
        "offers do not match exact runtime counters",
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
        # The shared evaluator also understands outcomes this fixture cannot
        # emit (for example expiration). Pass only its validated CPU inputs.
        cutoff_events = [
            {key: event[key] for key in event.keys() & CUTOFF_FIELDS}
            for event in class_events
        ]
        counts = summarize(class_offers, cutoff_events, cutoff, authoritative=True)
        # The shared evaluator's service uses first start to final end. Keep
        # that stage span distinct from actual per-segment execution time.
        counts["stage_elapsed_ns"] = counts.pop("service_ns")
        totals = []
        partial = absent = 0
        # A dropped record elsewhere does not invalidate a complete set of
        # validated execution intervals. Never sum an observed prefix as if
        # it covered the entire offer.
        for event in class_events:
            if event.get("finish_ns", cutoff + 1) > cutoff:
                continue
            segments = event["segments"]
            expected = expected_segments if event["kind"] == "ves" else 1
            if len(segments) == expected and all(
                "start_ns" in segment and "end_ns" in segment for segment in segments
            ):
                totals.append(
                    sum(segment["end_ns"] - segment["start_ns"] for segment in segments)
                )
            elif segments:
                partial += 1
            else:
                absent += 1
        counts["segment_execution_sum_ns"] = describe(totals) | {
            "partial": partial,
            "missing": absent,
        }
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
    if adaptive is not None:
        adaptive["dispatch_probes_by_variant"] = adaptive_variants
        if not reason and not adaptive["usable_windows"]:
            reason = "adaptive prefetch has no observed usable controller window"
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
        **({"adaptive_prefetch_audit": adaptive} if adaptive is not None else {}),
    }


def compare(trace, left, right, *, allow_adaptive_prefetch=False):
    left_summary, right_summary = (
        reconcile(trace, run, allow_adaptive_prefetch=allow_adaptive_prefetch)
        for run in (left, right)
    )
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
            event["id"]: event.get("actual", event.get("affine_sum"))
            for event in run["events"]
            if event["status"] == "completed"
        }

    def at_cutoff(run):
        return {
            event["id"]: event.get("actual", event.get("affine_sum"))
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
        "--workload", choices=("ts", "chase", "mixed", "affine-chase"), default="chase"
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
    replay_parser.add_argument("--input-witness", action="store_true")
    replay_parser.add_argument(
        "--load",
        choices=("none", "parked", "sibling-ts", "throughput", "integrated-smt"),
        default="none",
    )
    replay_parser.add_argument(
        "--admission", choices=("observe", "fixed", "adaptive"), default="observe"
    )
    replay_parser.add_argument(
        "--prefetch", choices=("demand", "next", "adaptive-next"), default="demand"
    )
    replay_parser.add_argument("--cache", choices=("cold", "warm"), default="warm")
    replay_parser.add_argument(
        "--size", choices=("fits-llc", "exceeds-llc"), default="fits-llc"
    )
    check_parser = commands.add_parser("check")
    check_parser.add_argument("trace", type=Path)
    check_parser.add_argument("run", type=Path)
    check_parser.add_argument("--allow-adaptive-prefetch", action="store_true")
    compare_parser = commands.add_parser("compare")
    compare_parser.add_argument("trace", type=Path)
    compare_parser.add_argument("left", type=Path)
    compare_parser.add_argument("right", type=Path)
    compare_parser.add_argument("--allow-adaptive-prefetch", action="store_true")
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
                result.update(
                    reconcile(
                        trace,
                        result,
                        allow_adaptive_prefetch=args.prefetch == "adaptive-next",
                    )
                )
            elif args.command == "check":
                result = reconcile(
                    trace,
                    read_run(args.run),
                    allow_adaptive_prefetch=args.allow_adaptive_prefetch,
                )
            else:
                result = compare(
                    trace,
                    read_run(args.left),
                    read_run(args.right),
                    allow_adaptive_prefetch=args.allow_adaptive_prefetch,
                )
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
