"""Adapt validated offer ledgers and raw receipts to a common cutoff model."""

import hashlib
import importlib.util
import json
import math
import sys
from collections import Counter
from collections.abc import Sequence
from dataclasses import dataclass, field
from fractions import Fraction
from functools import lru_cache
from pathlib import Path

from whole_arm_descriptor import synthetic_window

BENCHMARKS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BENCHMARKS))
from evaluate import NATIVE_SIGNED_MAX, describe, validate_accounted_run
from evaluate import summarize as summarize_native_timing

SECOND = 1_000_000_000
TAIL_FLOORS = {"p99": 10_000, "p99.99": 1_000_000, "p99.999": 10_000_000}
COSTS = ("cpu_seconds_per_on_time", "peak_retained_bytes", "incremental_peak_rss_bytes")
UNDEFINED_DENOMINATOR = "undefined-denominator"


def fraction(numerator, denominator):
    return (
        Fraction(numerator, denominator)
        if numerator is not None and denominator
        else None
    )


def resource_metrics(resources, on_time):
    """Only observed CPU can yield an undefined (zero) completion denominator."""
    cpu = resources.get("cpu_ns")
    if on_time == 0 and cpu is not None:
        cpu_per_completion = UNDEFINED_DENOMINATOR
    else:
        cpu_per_completion = (
            fraction(cpu, SECOND * on_time) if on_time is not None else None
        )
    return {
        "cpu_seconds_per_on_time": cpu_per_completion,
        **{name: resources.get(name) for name in COSTS[1:]},
    }


def require(condition, message):
    if not condition:
        raise ValueError(message)


def natural(value, name):
    require(
        type(value) is int and 0 <= value <= NATIVE_SIGNED_MAX,
        f"{name} must be a nonnegative native integer",
    )
    return value


def same(actual, expected):
    # JSON equality keeps booleans distinct from integer counters.
    return json.dumps(actual, sort_keys=True) == json.dumps(expected, sort_keys=True)


def read_source(path):
    raw = path.read_bytes()
    return raw, hashlib.sha256(raw).hexdigest()


def decode_json(raw, *, parse_float=None):
    def unique_object(pairs):
        result = dict(pairs)
        require(len(result) == len(pairs), "duplicate JSON member")
        return result

    def reject_constant(value):
        raise ValueError(f"non-finite JSON constant: {value}")

    def finite_float(value):
        parsed = float(value)
        require(math.isfinite(parsed), "JSON number is outside finite float range")
        return parsed

    return json.loads(
        raw,
        object_pairs_hook=unique_object,
        parse_constant=reject_constant,
        parse_float=parse_float or finite_float,
    )


@lru_cache(maxsize=None)
def fixture_module(relative_path):
    spec = importlib.util.spec_from_file_location(
        relative_path, BENCHMARKS / relative_path
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@dataclass(frozen=True)
class Offer:
    kind: str
    arrival: int
    deadline: int | None


@dataclass(frozen=True)
class Observation:
    submit: int | None = None
    accept: int | None = None
    outcome: str | None = None
    terminal: int | None = None
    retired: int | None = None
    # Whether acceptance time is observed (including explicit nonacceptance).
    admission_known: bool = True


@dataclass
class Capture:
    rows: list[tuple[Offer, Observation]]
    cutoff: int
    losses: int | None
    resources: dict = field(default_factory=dict)
    drain_ns: int | None = None
    outstanding_after_drain: int | None = None
    effective_arm: object = None
    matched_settings: object = None
    # An accepted settlement in pressure controls does not identify useful work.
    success_known: bool = True
    limitations: list[str] = field(default_factory=list)
    native_observations: dict = field(default_factory=dict)
    contrast_observed: bool = True
    stage_timings: dict = field(default_factory=dict)


def extreme_tails(ordered: Sequence[int]) -> dict[str, int | None]:
    """Return descriptive extreme percentiles on one sorted arm/class population."""
    length = len(ordered)
    return {
        name: (
            ordered[length - length // (TAIL_FLOORS[name] // 100) - 1]
            if length >= TAIL_FLOORS[name]
            else None
        )
        for name in ("p99.99", "p99.999")
    }


def summarize(rows, cutoff, *, success_known=True):
    counts = dict.fromkeys(
        (
            "offered",
            "submitted",
            "never_submitted",
            "rejected",
            "accepted",
            "pending_admission",
            "expired",
            "failed",
            "stopped",
            "completed",
            "on_time",
            "due",
            "accepted_due",
            "accepted_misses",
            "all_offer_deadline_failures",
            "unfinished",
            "settled",
            "retired",
            "accepted_after_cutoff",
            "rejected_after_cutoff",
            "retirement_unobserved",
            "scheduled_after_cutoff",
        ),
        0,
    )
    delays = {
        key: []
        for key in (
            "producer_lag_ns",
            "reject_response_ns",
            "offer_to_completion_ns",
            "unfinished_age_ns",
            "unsubmitted_age_ns",
            "accepted_to_retirement_ns",
            "offer_to_retirement_ns",
        )
    }
    deadlines_known = success_known
    for offer, event in rows:
        if offer.arrival >= cutoff:
            counts["scheduled_after_cutoff"] += 1
            continue
        counts["offered"] += 1
        due = offer.deadline is not None and offer.deadline <= cutoff
        deadlines_known &= offer.deadline is not None
        ended = event.terminal is not None and event.terminal <= cutoff
        completed = ended and event.outcome == "success"
        on_time = (
            completed
            and offer.deadline is not None
            and event.terminal <= offer.deadline
        )
        counts["due"] += due
        counts["all_offer_deadline_failures"] += due and not on_time
        if event.submit is None or event.submit >= cutoff:
            counts["never_submitted"] += 1
            delays["unsubmitted_age_ns"].append(cutoff - offer.arrival)
            continue
        counts["submitted"] += 1
        delays["producer_lag_ns"].append(event.submit - offer.arrival)
        if ended and event.outcome == "rejected":
            counts["rejected"] += 1
            delays["reject_response_ns"].append(event.terminal - offer.arrival)
            continue
        # A TCP receive can prove progress before the send syscall returns.
        if ended or (event.accept is not None and event.accept <= cutoff):
            counts["accepted"] += 1
            counts["accepted_due"] += due
            counts["accepted_misses"] += due and not on_time
            if ended:
                counts["settled"] += 1
                if event.outcome in ("expired", "failed", "stopped"):
                    counts[event.outcome] += 1
            else:
                counts["unfinished"] += 1
                delays["unfinished_age_ns"].append(cutoff - offer.arrival)
        else:
            counts["pending_admission"] += 1
            counts["accepted_after_cutoff"] += event.accept is not None
            counts["rejected_after_cutoff"] += event.outcome == "rejected"
        if completed:
            counts["completed"] += 1
            counts["on_time"] += on_time
            delays["offer_to_completion_ns"].append(event.terminal - offer.arrival)
        if event.retired is not None:
            counts["retired"] += 1
            delays["offer_to_retirement_ns"].append(event.retired - offer.arrival)
            if event.accept is not None:
                delays["accepted_to_retirement_ns"].append(event.retired - event.accept)
        elif event.accept is not None or event.outcome in (
            "success",
            "failed",
            "expired",
            "stopped",
            "settled",
        ):
            counts["retirement_unobserved"] += 1
    if not deadlines_known:
        for key in (
            "on_time",
            "due",
            "accepted_due",
            "accepted_misses",
            "all_offer_deadline_failures",
        ):
            counts[key] = None
    if not success_known:
        for key in ("completed", "expired", "failed", "stopped"):
            counts[key] = None

    timings = {key: describe(samples) for key, samples in delays.items()}
    completed = delays["offer_to_completion_ns"]
    timings["offer_to_completion_ns"].update(
        extreme_tails(
            sorted(completed) if len(completed) >= TAIL_FLOORS["p99.99"] else ()
        )
    )
    if not success_known:
        timings["offer_to_completion_ns"] = dict.fromkeys(
            timings["offer_to_completion_ns"]
        )
    for metric, numerator, denominator in (
        ("rejection_fraction", "rejected", "offered"),
        ("unfinished_fraction", "unfinished", "offered"),
        ("accepted_miss_fraction", "accepted_misses", "accepted_due"),
        ("all_offer_deadline_failure_fraction", "all_offer_deadline_failures", "due"),
    ):
        counts[metric] = (
            Fraction(counts[numerator], counts[denominator])
            if counts[denominator]
            else None
        )
    return (
        counts
        | timings
        | {
            f"{key}_per_second": (
                Fraction(counts[key] * SECOND, cutoff)
                if counts[key] is not None
                else None
            )
            for key in ("offered", "submitted", "completed", "on_time")
        }
    )


def _synthetic_resources(raw):
    names = (
        "cpu_ns",
        "peak_retained_bytes",
        "peak_charge_bytes",
        "rss_baseline_bytes",
        "rss_peak_bytes",
    )
    for name in names:
        if raw.get(name) is not None:
            natural(raw[name], name)
    retained, charge = raw.get("peak_retained_bytes"), raw.get("peak_charge_bytes")
    require(
        retained is None or charge is None or retained <= charge,
        "retained exceeds total charge",
    )
    baseline, peak = raw.get("rss_baseline_bytes"), raw.get("rss_peak_bytes")
    require(
        baseline is None or peak is None or peak >= baseline, "RSS peak below baseline"
    )
    return {name: raw.get(name) for name in names} | {
        "incremental_peak_rss_bytes": (
            peak - baseline if baseline is not None and peak is not None else None
        )
    }


def _synthetic(trace, run):
    require(
        trace["format"] == "paired-score-synthetic-ledger-v1",
        "invalid synthetic ledger",
    )
    require(
        run["format"] == "paired-score-synthetic-capture-v1",
        "invalid synthetic capture",
    )
    cutoff = synthetic_window(trace)
    synthetic_window(run, expected=cutoff)
    rows = []
    counts = Counter(offered=0, accepted=0, rejected=0, delivered=0, retired=0)
    previous = 0
    for index, (offer, event) in enumerate(
        zip(trace["offers"], run["events"], strict=True)
    ):
        require(
            same(offer["id"], index) and same(event["id"], index),
            "invalid or duplicate disposition ID",
        )
        kind = offer["kind"]
        arrival = natural(offer["offer_ns"], "offer_ns")
        deadline = offer["deadline_ns"]
        require(
            isinstance(kind, str) and kind and previous <= arrival < cutoff,
            "invalid scheduled offer",
        )
        require(
            deadline is None or natural(deadline, "deadline_ns") > arrival,
            "invalid deadline",
        )
        previous = arrival
        times = [
            event[name]
            for name in ("submit_ns", "accept_ns", "terminal_ns", "retire_ns")
        ]
        submit, accept, terminal, retired = times
        for timestamp in times:
            if timestamp is not None:
                natural(timestamp, "event timestamp")
        outcome = event["outcome"]
        require(
            outcome in (None, "success", "rejected", "expired", "failed", "stopped"),
            "unknown outcome",
        )
        require(
            submit is None or arrival <= submit < cutoff, "submit outside offer window"
        )
        require(
            accept is None or submit is not None and submit <= accept,
            "accept without submission",
        )
        require(
            (terminal is None) == (outcome is None),
            "terminal timestamp/outcome mismatch",
        )
        if submit is None or outcome == "rejected":
            require(
                accept is None and retired is None, "nonaccepted offer claims ownership"
            )
        if terminal is not None:
            lower = submit if outcome == "rejected" else accept
            require(
                lower is not None and lower <= terminal, "terminal without prerequisite"
            )
        if retired is not None:
            require(
                terminal is not None and terminal <= retired, "retired without terminal"
            )
        if outcome == "expired":
            require(
                deadline is not None and terminal >= deadline, "expired before deadline"
            )
        counts["offered"] += submit is not None
        counts["accepted"] += accept is not None
        counts["rejected"] += outcome == "rejected"
        counts["delivered"] += terminal is not None and outcome != "rejected"
        counts["retired"] += retired is not None
        rows.append(
            (
                Offer(kind, arrival, deadline),
                Observation(submit, accept, outcome, terminal, retired),
            )
        )
    require(
        same(run["runtime_counts"], dict(counts)),
        "authoritative counters disagree with dispositions",
    )
    require(
        counts["offered"] == counts["accepted"] + counts["rejected"],
        "submitted offer has no admission disposition",
    )
    drain = run["drain_end_ns"]
    outstanding = run["outstanding_after_drain"]
    if drain is not None:
        require(natural(drain, "drain_end_ns") >= cutoff, "drain end before cutoff")
        require(
            natural(outstanding, "outstanding_after_drain")
            == counts["accepted"] - counts["retired"],
            "drain count disagrees with accepted/retired obligations",
        )
        require(
            all(
                max(
                    t
                    for t in (cutoff, event.accept, event.terminal, event.retired)
                    if t is not None
                )
                <= drain
                for _, event in rows
            ),
            "drain end before observed work",
        )
    else:
        require(outstanding is None, "missing drain end with a claimed drain count")
    resources = _synthetic_resources(run["resources"])
    by_class = run["resources"].get("by_class", {})
    require(
        by_class.keys() <= {offer.kind for offer, _ in rows},
        "unoffered class claims resource attribution",
    )
    attributed = {kind: _synthetic_resources(raw) for kind, raw in by_class.items()}
    for name in ("cpu_ns", "peak_retained_bytes", "peak_charge_bytes"):
        observed = [raw[name] for raw in attributed.values() if raw[name] is not None]
        limit = resources[name]
        if observed and limit is not None:
            check = sum(observed) if name == "cpu_ns" else max(observed)
            require(check <= limit, f"class attribution exceeds process {name}")
    resources["by_class"] = attributed
    return Capture(
        rows,
        cutoff,
        natural(run["lost_records"], "lost_records"),
        resources,
        drain - cutoff if drain is not None else None,
        outstanding,
        run["arm"],
        run["settings"],
    )


def _cpu(trace, run, *, scan, research_adaptive=False):
    observations = {}
    contrast_observed = False
    if scan:
        require(
            run["accounting"] == "authoritative-v1", "expected native scan accounting"
        )
        observations["missing_trace_timestamps"] = validate_accounted_run(trace, run)
        timing = summarize_native_timing(
            trace["offers"], run["events"], trace["window_ns"], authoritative=True
        )
        native_summary = {"overall": timing, "by_class": {"scan": timing}}
        timing_keys = ("acceptance_ns", "queue_ns", "service_ns")
        effective = run["work"]["kind"]
        settings = run["accounting"]
        limitations = [
            "scan capture has no policy contrast or exact bounded-drain measurement"
        ]
    else:
        cpu = fixture_module("cpu-workloads/cpu_workloads.py")
        native_summary = cpu.reconcile(
            trace, run, allow_adaptive_prefetch=research_adaptive
        )
        timing_keys = (
            "acceptance_ns",
            "queue_ns",
            "stage_elapsed_ns",
            "segment_execution_sum_ns",
        )
        coverage = native_summary["sibling_segments"]
        observations["sibling_segments"] = coverage
        contrast_observed = coverage is None
        if coverage is not None:
            # The validator's top-level reason prioritizes trace loss. Check the
            # validated placement, coverage and sibling activity independently.
            sibling = run["sibling"]
            duration = sibling["end_ns"] - sibling["start_ns"]
            if run["modes"]["load"] == "sibling-ts":
                occupied = (
                    sibling["checked_hops"] > 0
                    and 5 * sibling["cpu_ns"] >= 4 * duration
                )
            else:
                occupied = (
                    sibling["checked_hops"] == 0 and 20 * sibling["cpu_ns"] <= duration
                )
            contrast_observed = (
                occupied and 0 < coverage["covered"] == coverage["observed"]
            )
        effective = run["modes"]
        settings = {name: run[name] for name in ("topology", "controls", "threads")}
        settings["work"] = {
            key: value for key, value in run["work"].items() if key != "graph_hash_u64"
        }
        limitations = ["CPU capture does not time the end of drain"]
        if not contrast_observed:
            limitations.append("requested sibling condition not observed")
        elif native_summary.get("reason") and not run["lost_records"]:
            limitations.append(native_summary["reason"])
        if adaptive := native_summary.get("adaptive_prefetch_audit"):
            observations["adaptive_prefetch"] = adaptive
            contrast_observed &= adaptive["usable_windows"] > 0
    stage_timings = {
        kind: {key: values[key] for key in timing_keys}
        for kind, values in native_summary["by_class"].items()
    }
    stage_timings["@run"] = {key: native_summary["overall"][key] for key in timing_keys}
    events = {event["id"]: event for event in run["events"]}
    rows = []
    for offer in trace["offers"]:
        event = events[offer["id"]]
        outcome = {"completed": "success", "rejected": "rejected", "unsubmitted": None}[
            event["status"]
        ]
        terminal = event.get("finish_ns", event.get("reject_ns"))
        rows.append(
            (
                Offer(offer["kind"], offer["offer_ns"], offer["deadline_ns"]),
                Observation(
                    event.get("submit_ns"),
                    event.get("accept_ns"),
                    outcome,
                    terminal,
                    admission_known=outcome != "success" or "accept_ns" in event,
                ),
            )
        )
    resources = run.get("resources", {})
    cpu_ns = resources.get("pre_serialization_cpu_ns")
    if cpu_ns is not None:
        natural(cpu_ns, "pre_serialization_cpu_ns")
    observed_resources = {"cpu_ns": cpu_ns}
    for key in (
        "peak_process_rss_bytes",
        "managed_payload_capacity_bytes",
        "resident_payload_capacity_bytes",
    ):
        if key in resources:
            observed_resources[key] = natural(resources[key], key)
    return Capture(
        rows,
        trace["window_ns"],
        run["lost_records"],
        observed_resources,
        effective_arm=effective,
        matched_settings=settings,
        limitations=limitations,
        native_observations=observations,
        contrast_observed=contrast_observed,
        stage_timings=stage_timings,
    )


def _io(trace, run):
    io = fixture_module("io-workloads/replay.py")
    io.validate_ledger(trace)
    kind = trace["kind"]
    require(
        run["workload"] == kind and run["arm"] in io.ARMS[kind],
        "I/O workload or arm mismatch",
    )
    cpu = natural(run["cpu"], "cpu")
    io.check_native_offers(trace, run["offers"])
    io.reconcile(trace, run["offers"])
    cutoff = trace["window_ns"]
    binary = run["binary_sha256"]
    require(
        isinstance(binary, str)
        and len(binary) == 64
        and all(char in "0123456789abcdef" for char in binary),
        "invalid I/O binary digest",
    )
    settings = {"cpu": cpu, "binary_sha256": binary}
    limitations = []
    if kind == "file":
        delays = io.file_delays(run)
        effective = run["backend"]
        limitations.append(
            "FILE fixed and repeat use the same path; arm label is not an effective contrast"
        )
        settings.update(
            backend=run["backend"], arena_capacity_bytes=run["arena_capacity_bytes"]
        )
        losses = run["trace_losses"]
        resources = {"sampled_peak_retained_bytes": run["peak_retained_bytes"]}
        end = run["reclaimed_ns"]
    else:
        delays = io.tcp_delays(run)
        effective = run["actual_backend"]
        if effective != run["arm"]:
            limitations.append("TCP requested backend fell back")
        settings.update(socket_capacity_bytes=run["producer_socket_send_buffer_bytes"])
        resources, losses = {}, None
        end = max(
            [
                run["context_retired_ns"],
                *[chunk["lease_return_ns"] for chunk in run["chunks"]],
            ]
        )
    if "process_lifetime_usage" in run:
        usage = run["process_lifetime_usage"]
        resources["process_lifetime_cpu_ns"] = 1_000 * (
            natural(usage["user_us"], "process user CPU")
            + natural(usage["system_us"], "process system CPU")
        )
        resources["peak_process_rss_bytes"] = natural(
            usage["peak_rss_bytes"], "process peak RSS"
        )
    rows = []
    for offer, event in zip(trace["offers"], run["offers"], strict=True):
        terminal = outcome = None
        for key, name in (
            ("reject_ns", "rejected"),
            ("expire_ns", "expired"),
            ("failed_ns", "failed"),
            ("delivery_ns", "success"),
        ):
            if key in event:
                terminal, outcome = event[key], name
        retired = None
        if kind == "file" and "accept_ns" in event:
            stage = run["file_stages"][offer["id"]]
            retired = stage.get(
                "output_return_ns", stage["descriptor_closed_observed_ns"]
            )
        rows.append(
            (
                Offer(kind, offer["offer_ns"], offer["deadline_ns"]),
                Observation(
                    event.get("attempt_ns"),
                    event.get("accept_ns"),
                    outcome,
                    terminal,
                    retired,
                ),
            )
        )
    return Capture(
        rows,
        cutoff,
        losses,
        resources,
        max(0, end - cutoff),
        0,
        effective,
        settings,
        limitations=limitations,
        native_observations={"stage_delays": delays, "drain_end_ns": end},
    )


def _pressure(trace, run):
    pressure = fixture_module("pressure-workloads/workloads.py")
    pressure.native_input(trace)
    pressure.reconcile(trace, run)
    mode = trace["mode"]
    require(run["workload"] == mode, "pressure workload mismatch")
    resources = {}
    if mode == "memory":
        # These are samples, not exact peaks. They can provide lower bounds
        # but are never substituted for exact comparative cost.
        samples = run["samples"]
        charge_samples = [
            natural(row["retained_bytes"], "retained sample")
            + natural(row["reserved_bytes"], "reserved sample")
            for row in samples
        ]
        require(
            charge_samples and same(max(charge_samples), run["peak_charge_bytes"]),
            "pressure charge samples disagree",
        )
        resources["sampled_peak_charge_bytes"] = run["peak_charge_bytes"]
        retained = max(row["retained_bytes"] for row in samples)
        require(
            same(retained, run["peak_retained_bytes"]),
            "pressure retained samples disagree",
        )
        resources["sampled_peak_retained_bytes"] = retained
        rss = [row.get("process_rss_bytes") for row in samples]
        for value in rss:
            if value is not None:
                natural(value, "sampled RSS")
        incremental = (
            max(value for value in rss if value is not None) - rss[0]
            if rss[0] is not None
            else None
        )
        require(
            same(incremental, run.get("incremental_sampled_process_rss_bytes")),
            "pressure incremental RSS samples disagree",
        )
        resources["sampled_incremental_rss_bytes"] = incremental
    end = outstanding = None
    if mode == "shutdown":
        quiescent, joined, reclaimed = [
            natural(run[key], key)
            for key in ("quiescent_ns", "joined_ns", "reclaimed_ns")
        ]
        require(
            quiescent <= joined <= reclaimed, "invalid shutdown retirement chronology"
        )
        # Reclaimed bytes alone do not account for all obligations.
        resources["bytes_after_reclaim"] = natural(
            run["reclamation"]["bytes_after_reclaim"], "reclaimed domain bytes"
        )
        # Shutdown may finish before the end of the offer ledger.
        end = max(0, reclaimed - trace["cutoff_ns"])
    rows = []
    flow_release = []
    for offer, event in zip(trace["offers"], run["events"], strict=True):
        status = event["status"]
        released = event.get("flow_retired_ns")
        terminal = event.get("finish_ns", event.get("reject_ns"))
        if released is not None:
            require(
                status == "accepted"
                and event["accept_ns"]
                <= natural(released, "flow_retired_ns")
                <= terminal,
                "pressure flow release chronology disagrees",
            )
            # The runner names its memory_released event flow_retired_ns.
            # Delivery and other obligations can still be live at this point.
            flow_release.append(released - event["accept_ns"])
        if "reject_ns" in event:
            require(
                status == "rejected"
                and event["submit_ns"]
                <= natural(terminal, "reject_ns")
                <= event["decision_ns"],
                "pressure rejection chronology disagrees",
            )
        elif mode == "memory" and status == "rejected":
            # Decision is the observed return of the synchronous reserve call.
            terminal = event["decision_ns"]
        rows.append(
            (
                Offer(offer["kind"], offer["offer_ns"], None),
                Observation(
                    event.get("submit_ns"),
                    event.get("accept_ns"),
                    {
                        "accepted": "settled",
                        "rejected": "rejected",
                        "unsubmitted": None,
                    }[status],
                    terminal,
                ),
            )
        )
    losses = run.get("lost_records")
    if losses is not None:
        natural(losses, "lost_records")
    return Capture(
        rows,
        trace["cutoff_ns"],
        losses,
        resources,
        end,
        outstanding,
        effective_arm=mode,
        matched_settings=run.get("cpu"),
        success_known=False,
        limitations=[
            "pressure control has no paired policy contrast or delivered-success/deadline population"
        ],
        native_observations={
            "accept_to_flow_memory_release_ns": describe(flow_release)
        },
    )


def adapt(adapter, trace, digest, run, *, research_adaptive=False):
    """Revalidate raw receipts instead of consuming embedded summary objects."""
    pinned = "ledger_sha256" if adapter == "native-io" else "trace_sha256"
    require(run[pinned] == digest, "capture ledger digest does not match pinned bytes")
    if adapter == "synthetic":
        return _synthetic(trace, run)
    if adapter in ("native-scan", "native-cpu"):
        return _cpu(
            trace,
            run,
            scan=adapter == "native-scan",
            research_adaptive=research_adaptive,
        )
    if adapter == "native-io":
        return _io(trace, run)
    if adapter == "native-pressure":
        return _pressure(trace, run)
    raise ValueError(f"unknown adapter: {adapter}")
