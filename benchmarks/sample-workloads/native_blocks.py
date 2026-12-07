"""Replay up to three short native development blocks or audit paired streams."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import time
from types import SimpleNamespace

from sample_accounting import digest, encode, match_pair, ns, records
from native_policy import (
    POLICIES,
    SHUTDOWN_ARENA_BYTES,
    inspect_policy,
    shutdown_chronology,
)
from sample_design import (
    COUNTS,
    LOADS,
    MAX_RECORD_BYTES,
    PRESSURE,
    QUOTAS,
    block_seeds,
    cache_geometry,
    geometry,
)


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from evaluate import read_json, validate_accounted_run
from scan_prime import warm_prime_sum

CPU_CASES = ("chase", "mixed", "affine-chase")
ADAPTERS = {
    **dict.fromkeys(CPU_CASES, "cpu-workloads/cpu_workloads.py"),
    **dict.fromkeys(PRESSURE, "pressure-workloads/workloads.py"),
    "scan": "scan.py",
    "file": "io-workloads/replay.py",
    "tcp": "io-workloads/replay.py",
}


class Unsupported(ValueError):
    """The selected mode cannot be established by this adapter."""


def native(binary, arguments, script):
    result = subprocess.run(
        [binary, *map(str, arguments)],
        input=script,
        text=True,
        capture_output=True,
        timeout=25,
    )
    if result.returncode:
        detail = result.stderr.strip()
        if re.search(
            r"\bcause=(?:6\b|7 .*?\bnative(?:_status)?=(?:1|13|38)\b)", detail
        ):
            raise Unsupported(detail)
        raise ValueError(f"native replay failed: {detail}")
    if len(result.stdout) > MAX_RECORD_BYTES:
        raise ValueError("native block exceeds the capture bound")
    return read_json(result.stdout, strict_numbers=True)


def normalize(fixture, ledger, raw):
    captures = raw["offers"] if fixture in ("file", "tcp") else raw["events"]
    rows = []
    stops = {row["id"]: row for row in raw.get("stops", ())}
    for offer, event in zip(ledger["offers"], captures, strict=True):
        index = offer["id"]
        if event["id"] != index:
            raise ValueError("native capture is not in authoritative offer order")
        kind = offer.get("kind", fixture)
        submit = event.get("attempt_ns", event.get("submit_ns"))
        accept = event.get("accept_ns")
        terminal = event.get("finish_ns")
        effects = event.get("confirmed_bytes", 0)
        if submit is None:
            outcome = "unsubmitted"
        elif fixture in ("file", "tcp"):
            labels = {
                "reject_ns": "rejected",
                "expire_ns": "expired",
                "failed_ns": "failed",
                "delivery_ns": "completed",
            }
            (boundary,) = (key for key in labels if key in event)
            outcome, terminal = labels[boundary], event[boundary]
        elif event["status"] == "rejected":
            outcome, terminal = "rejected", event.get("reject_ns", event["decision_ns"])
        elif terminal is not None:
            outcome = "completed"
        else:
            outcome = "pending"
        unknown = (
            fixture == "file"
            and outcome in ("failed", "expired")
            and raw["file_stages"][index].get("failure_stage") == "write"
            and not raw["file_stages"][index]["readback_verified"]
        )
        stop_time = payload_return = None
        if kind == "target":
            kind = offer["target_phase"]
            stop = stops[index]
            if outcome == "completed":
                if (
                    stop["phase"] != kind
                    or not stop["file_closed"]
                    or stop["confirmed_bytes"] != stop["observed_written_bytes"]
                ):
                    raise ValueError("cancel stop phase, ownership or effect mismatch")
                effects = stop["confirmed_bytes"]
                stop_time, payload_return = stop["stop_ns"], stop["payload_returned_ns"]
                # Value is a real effect, including a write racing stop.
                outcome = {0: "completed", 1: "failed", 2: "stopped"}[
                    stop["outcome_code"]
                ]
        elif fixture == "memory":
            kind = f"{'fill' if index < 8 else 'replace' if index < 12 else 'release'}/{kind}"
        elif fixture == "shutdown":
            phase = {"pre": "open", "post": "sealed", "overlap": "overlap"}
            kind = phase.get(event.get("seal_phase"), "unknown") + "/work"
        rows.append(
            {
                "id": index,
                "population": kind,
                "submit": submit,
                "accept": accept,
                "arrival": event.get("arrival_ns", submit),
                "outcome": outcome,
                "terminal": terminal,
                "confirmed_effect_bytes": effects,
                "unknown_effects": unknown,
                "send_return_after_delivery": fixture == "tcp",
                "acceptance_lost": bool(raw.get("lost_records"))
                and event.get("status") == "completed"
                and accept is None,
                "stop": stop_time,
                "payload_return": payload_return,
            }
        )
    return rows


def pressure_resources(fixture, raw):
    if fixture == "memory":
        samples = raw["samples"]
        unit = 512 * 1024
        cap = 6 * unit
        mapped = 8 * unit
        exact_fields = (
            "peak_charge_bytes",
            "peak_retained_bytes",
            "peak_reserved_bytes",
            "retained_before_cleanup_bytes",
        )
        if (
            (
                ns(raw["unit_bytes"]),
                ns(raw["retention_cap_bytes"]),
                ns(raw["mapping_cap_bytes"]),
            )
            != (unit, cap, mapped)
            or len(samples) < 2
            or any(ns(raw[field]) > cap for field in exact_fields)
            or samples[0]["mapped_bytes"] != mapped
            or samples[-1]["retained_bytes"]
            or samples[-1]["reserved_bytes"]
            or samples[-1]["mapped_bytes"]
            or any(
                ns(row["retained_bytes"]) + ns(row["reserved_bytes"]) > cap
                or ns(row["mapped_bytes"]) not in (0, mapped)
                or (
                    row["reserved_before_materialize_bytes"] is not None
                    and ns(row["reserved_before_materialize_bytes"]) != unit
                )
                or (
                    row["resident_bytes"] is not None
                    and ns(row["resident_bytes"]) > row["mapped_bytes"]
                )
                for row in samples
            )
        ):
            raise ValueError("memory sample exceeds budget or leaks a lease/mapping")
        observed_retained = max(row["retained_bytes"] for row in samples)
        if (
            raw["peak_retained_bytes"] != observed_retained
            or raw["peak_charge_bytes"] != observed_retained
            or raw["peak_reserved_bytes"]
            != max(
                (
                    row["reserved_before_materialize_bytes"]
                    for row in samples
                    if row["reserved_before_materialize_bytes"] is not None
                ),
                default=0,
            )
            or raw["retained_before_cleanup_bytes"] != samples[-2]["retained_bytes"]
        ):
            raise ValueError("memory charge peaks disagree with exact native samples")
        resident = [row["resident_bytes"] for row in samples if row["mapped_bytes"]]
        rss = [row["process_rss_bytes"] for row in samples]
        incremental = None
        if all(value is not None for value in rss):
            incremental = max(map(ns, rss)) - rss[0]
            if incremental != raw["incremental_sampled_process_rss_bytes"]:
                raise ValueError(
                    "memory RSS summary disagrees with native observations"
                )
        return {
            "retained_peak_exact_bytes": raw["peak_retained_bytes"],
            "mapping_exact_bytes": mapped,
            "resident_peak_sampled_bytes": (
                max(resident) if all(value is not None for value in resident) else None
            ),
            "rss_incremental_sampled_bytes": incremental,
            "reclaim_compaction_scope": "host-read-only-context",
            "pmu_scope": "sampler-thread; missing counters stay null",
            "actual_dram_traffic_bytes": None,
        }
    if fixture == "cancel":
        stops = [item for item in raw["stops"] if item.get("stop_ns") is not None]
        retained = [ns(item["retained_at_stop_bytes"]) for item in stops]
        if any(value > 64 for value in retained) or any(
            ns(item["owned_native_at_stop"]) > 1 for item in stops
        ):
            raise ValueError("cancel stop exceeds retained payload cap")
        return {
            "retained_at_stop_peak_sampled_bytes": max(retained, default=None),
            "cancel_acknowledgement_ns": None,
        }
    joined = ns(raw["reclamation"]["bytes_after_join"])
    reclaimed = ns(raw["reclamation"]["bytes_after_reclaim"])
    checkpoints = [raw["at_seal"]]
    if raw["timeout"] is not None:
        checkpoints.append(raw["timeout"])
    if (
        joined != SHUTDOWN_ARENA_BYTES
        or reclaimed != 0
        or any(ns(point["retained_bytes"]) != joined for point in checkpoints)
    ):
        raise ValueError("shutdown arena must retain one base page through join")
    return {
        "retained_peak_exact_bytes": joined,
        "retained_after_reclaim_bytes": reclaimed,
    }


def scan_placement(cpu, expected, size):
    # Use the same Linux cache topology reader as the managed CPU adapter.
    helper = runpy.run_path(str(ROOT / ADAPTERS["chase"]))
    try:
        llc = helper["topology"](cpu, None, None, False)["llc"]
    except helper["Unsupported"] as error:
        raise Unsupported(str(error)) from error
    actual = "fits-llc" if size <= llc["bytes"] else "exceeds-llc"
    if actual != expected:
        raise Unsupported(f"scan input is {actual}; requested {expected}")
    return llc


def prepare(args, adapter, area, seed, pair_seed):
    fixture = args.fixture
    count = args.count or area["offers_per_block"]
    window = args.cutoff_ns or area["cutoff_ns"]
    spacing = area["spacing_ns"]
    if fixture in PRESSURE:
        if args.count is not None:
            raise ValueError("pressure lifecycle block counts are fixed by the fixture")
        seal = spacing * 7 if fixture == "shutdown" else None
        trace = adapter["generate"](
            fixture,
            seed,
            window,
            seal,
            args.timeout_control,
            args.no_observers,
            geometry=args.load,
        )
        if fixture == "shutdown" or fixture == "memory":
            for row in trace["offers"]:
                row["deadline_ns"] = row["offer_ns"] + args.deadline_ns
        elif fixture == "cancel":
            for row in trace["offers"]:
                if row["kind"] == "background":
                    row["deadline_ns"] = row["offer_ns"] + args.deadline_ns
        # Native pressure input validation uses the unmodified action ledger.
        original = {
            **trace,
            "offers": [
                {key: value for key, value in row.items() if key != "deadline_ns"}
                for row in trace["offers"]
            ],
        }
        return trace, adapter["native_input"](original)
    if fixture in CPU_CASES:
        trace = adapter["generate"](
            SimpleNamespace(
                seed=seed,
                workload=fixture,
                count=count,
                window_ns=window,
                spacing_ns=spacing,
                deadline_ns=args.deadline_ns,
                table_elements=args.elements,
                chains=8,
                hops=64,
                mix_seed=seed if fixture != "chase" else None,
            )
        )
        trace["seed"] = pair_seed
        return trace, None
    if fixture == "scan":
        trace = adapter["generate"](
            seed=seed,
            count=count,
            window_ns=window,
            spacing_ns=spacing,
            deadline_ns=args.deadline_ns,
            buffer_elements=args.elements,
        )
        return trace, adapter["native_input"](trace)
    trace = adapter["generate"](
        fixture,
        seed=seed,
        count=count,
        window_ns=window,
        spacing_ns=spacing,
        deadline_ns=args.deadline_ns,
    )
    return trace, adapter["native_input"](trace) if fixture == "file" else None


def inspect_capture(fixture, adapter, trace, raw, controls, requested):
    """Reconcile the same effective evidence during capture and offline audit."""
    mode, prefetch = requested["mode"], requested["prefetch"]
    status = "captured"
    if fixture not in CPU_CASES and prefetch is not None:
        raise ValueError("prefetch mode is inapplicable to this fixture")
    if fixture in CPU_CASES:
        adapter["reconcile"](trace, raw)
        effective = {key: raw["modes"][key] for key in ("admission", "prefetch")}
        if (
            effective != {"admission": mode, "prefetch": prefetch}
            or raw["modes"]["cache"] != controls["cache"]
            or raw["modes"]["load"] != "none"
            or raw["topology"]["foreground_cpu"] != controls["cpu"]
            or raw["topology"]["producer_cpu"] != controls["producer_cpu"]
            or raw["controls"]["pause_cpu_until_ns"] != controls["pause_ns"]
            or raw["controls"]["hold_after"] != len(trace["offers"])
            or raw["controls"]["size"] != controls["working_set"]
        ):
            raise ValueError(
                "effective CPU mode or controls contradict the requested arm"
            )
        dimension = cache_geometry(
            fixture,
            controls["working_set"],
            raw["topology"]["llc"]["bytes"],
            trace["table_elements"],
        )
        if controls.get("target_llc_bytes") not in (
            None,
            dimension["target_llc_bytes"],
        ):
            raise ValueError("effective CPU LLC differs from the declared target")
        count = len(trace["offers"])
        payload = dimension["input_bytes"] + 8 * trace["chains"] * count
        if fixture == "affine-chase":
            payload += 4 * adapter["AFFINE_ELEMENTS"] * count
        resources = raw["resources"] | {"incremental_rss_bytes": None}
        if ns(resources["managed_payload_capacity_bytes"]) != payload:
            raise ValueError("CPU payload capacity disagrees with the ledger")
        for field in (
            "pre_serialization_cpu_ns",
            "peak_process_rss_bytes",
            "measurement_minor_faults",
            "measurement_major_faults",
        ):
            ns(resources[field])
    elif fixture == "scan":
        validate_accounted_run(trace, raw)
        effective = {"admission": "observe"}
        if type(raw["cpu"]) is not int or raw["cpu"] != controls["cpu"]:
            raise ValueError("effective scan mode or CPU contradicts the requested arm")
        current = (
            "deferred_trace_drain" in raw
            or "defer_trace_drain" in controls
            or "target_llc_bytes" in controls
            or "policy_evidence_version" in controls
        )
        if current and (
            type(controls.get("defer_trace_drain")) is not bool
            or raw.get("deferred_trace_drain") is not controls["defer_trace_drain"]
        ):
            raise ValueError(
                "scan trace drain setting is missing or contradicts the requested control"
            )
        if current or "cache_preparation" in raw or "llc" in raw:
            cache, llc = raw.get("cache_preparation"), raw.get("llc")
            if not isinstance(cache, dict):
                raise ValueError("missing or invalid scan cache-preparation evidence")
            if not isinstance(llc, dict):
                raise ValueError("missing or invalid scan LLC evidence")
            if cache.get("mode") != controls["cache"] or cache["mode"] not in (
                "warm",
                "cold",
            ):
                raise ValueError(
                    "scan cache preparation contradicts the requested control"
                )
            prime = cache.get("prime_sum")
            if (
                type(prime) is not int
                or not 0 <= prime < 2**63
                or (cache["mode"] == "cold" and prime != 0)
            ):
                raise ValueError("invalid scan cache-preparation prime sum")
            line = llc.get("line_bytes")
            shared = llc.get("shared_cpus")
            if (
                type(line) is not int
                or not 4 <= line <= 1024
                or line & (line - 1)
                or type(llc.get("level")) is not int
                or llc["level"] < 1
                or not isinstance(shared, list)
                or any(type(cpu) is not int or cpu < 0 for cpu in shared)
                or shared != sorted(set(shared))
                or raw["cpu"] not in shared
            ):
                raise ValueError("invalid scan LLC line size or CPU placement evidence")
            cache_geometry(
                fixture,
                controls["working_set"],
                llc.get("bytes"),
                trace["buffer_elements"],
            )
            if llc["bytes"] % line:
                raise ValueError("scan LLC capacity is not cache-line aligned")
            if controls.get("target_llc_bytes") not in (None, llc["bytes"]):
                raise ValueError("effective scan LLC differs from the declared target")
            if cache["mode"] == "warm" and prime != warm_prime_sum(trace, line):
                raise ValueError(
                    "scan cache-preparation prime sum disagrees with the ledger"
                )
        resources = raw["resources"] | {"incremental_rss_bytes": None}
    elif fixture in PRESSURE:
        adapter["reconcile"](trace, raw)
        if (
            raw["workload"] != fixture
            or ("cpu" in raw and raw["cpu"] != controls["cpu"])
            or (
                fixture == "memory"
                and raw.get("observers_enabled", not controls["no_observers"])
                is not (not controls["no_observers"])
            )
            or (
                fixture == "shutdown"
                and (
                    raw["shutdown_mode"] != "drain"
                    or (raw.get("observation_deadline_ns") is not None)
                    != controls["timeout_control"]
                )
            )
        ):
            raise ValueError(
                "effective pressure mode or controls contradict the requested arm"
            )
        effective = {"mode": fixture}
        resources = pressure_resources(fixture, raw) | {
            "process_lifetime_usage": raw["process_lifetime_usage"]
        }
        if fixture == "shutdown":
            # Lifecycle evidence predates the optional policy witness.
            shutdown_chronology(trace, raw)
            if raw["timed_out"]:
                status = "partial-shutdown"
        if fixture == "memory" and (
            controls["no_observers"]
            or resources["resident_peak_sampled_bytes"] is None
            or resources["rss_incremental_sampled_bytes"] is None
        ):
            status = "required-observations-unavailable"
    else:
        adapter["check_native_offers"](trace, raw["offers"])
        adapter["reconcile"](trace, raw["offers"])
        adapter[f"{fixture}_delays"](raw)
        if (
            raw["workload"] != fixture
            or raw["arm"] != mode
            or raw["cpu"] != controls["cpu"]
        ):
            raise ValueError(
                "effective I/O request or controls contradict the requested arm"
            )
        effective = {
            "backend": raw["actual_backend"] if fixture == "tcp" else raw["backend"]
        }
        resources = raw["process_lifetime_usage"] | {"incremental_rss_bytes": None}
        if fixture == "tcp" and raw["fallback"]:
            status = "backend-fallback"
    if raw.get("lost_records") not in (0, None):
        status = "trace-loss"
    if fixture in POLICIES:
        policy, limits, exercised = inspect_policy(fixture, trace, raw, controls, mode)
        if policy:
            effective.update(policy)
            resources["resource_limits"] = limits
            if fixture == "cancel":
                background = sum(
                    offer["kind"] == "background"
                    and event.get("finish_ns", trace["cutoff_ns"] + 1)
                    <= trace["cutoff_ns"]
                    for offer, event in zip(trace["offers"], raw["events"], strict=True)
                )
                load_index = LOADS.index(trace["geometry"])
                exercised &= background >= QUOTAS["cancel"]["background"][load_index]
            if status == "captured" and not exercised:
                status = "policy-not-exercised"
    if fixture in PRESSURE or fixture in ("file", "tcp"):
        usage = raw["process_lifetime_usage"]
        for field in (
            "user_us",
            "system_us",
            "peak_rss_bytes",
            "minor_faults",
            "major_faults",
        ):
            ns(usage[field])
    return resources, status, effective


def replay(args, adapter, trace, script):
    fixture = args.fixture
    if fixture in CPU_CASES:
        native_args = SimpleNamespace(
            binary=args.binary,
            cpu=args.cpu,
            producer_cpu=args.producer_cpu,
            sibling_cpu=None,
            load="none",
            size=args.working_set,
            cache=args.cache,
            admission=args.mode,
            prefetch=args.prefetch,
            pause_cpu_until_ns=args.pause_ns,
            hold_after=None,
        )
        try:
            return adapter["replay"](native_args, trace)
        except adapter["Unsupported"] as error:
            raise Unsupported(str(error)) from error
    if fixture == "scan":
        llc = scan_placement(args.cpu, args.working_set, 4 * args.elements)
        options = [args.cpu, args.cache, llc["line_bytes"]]
        if args.defer_trace_drain:
            options.append("--defer-trace-drain")
        if args.mode == "fixed":
            options.append("--fixed-admission")
        raw = native(args.binary, options, script)
        raw["llc"] = llc
        return raw
    if fixture in PRESSURE:
        options = [args.cpu]
        if args.mode != fixture:
            options.append(args.mode)
        return native(args.binary, options, script)
    if fixture == "file":
        return native(args.binary, (fixture, args.mode, args.cpu), script)
    return adapter["replay"](encode(trace).encode(), args.binary, args.mode, args.cpu)


def development(args):
    if (
        not 0 <= args.pair < 16
        or not 1 <= args.blocks <= 3
        or args.deadline_ns <= 0
        or args.cpu not in os.sched_getaffinity(0)
        or args.count is not None
        and not 1 <= args.count <= 256
        or args.cutoff_ns is not None
        and not 0 < args.cutoff_ns <= 250_000_000
    ):
        raise ValueError("development replay exceeds fixture bounds or CPU affinity")
    fixture = args.fixture
    cpu = fixture in CPU_CASES
    needs_geometry = cpu or fixture == "scan"
    if (
        needs_geometry
        != all(
            value is not None for value in (args.cache, args.working_set, args.elements)
        )
        or not needs_geometry
        and any(
            value is not None for value in (args.cache, args.working_set, args.elements)
        )
    ):
        raise ValueError(
            "set cache mode, working-set class and elements together for CPU fixtures"
        )
    if (
        (
            cpu
            and (
                args.mode not in ("observe", "fixed")
                or args.prefetch is None
                or args.producer_cpu is None
            )
        )
        or (fixture in POLICIES and args.mode not in POLICIES[fixture][1])
        or (fixture == "tcp" and args.mode not in ("one-shot", "multishot"))
        or (
            not cpu
            and (
                args.prefetch is not None
                or args.producer_cpu is not None
                or args.pause_ns
            )
        )
        or (args.timeout_control and fixture != "shutdown")
        or (args.no_observers and fixture != "memory")
        or (args.defer_trace_drain and fixture != "scan")
    ):
        raise Unsupported(
            "requested fixture/mode or development control is unavailable"
        )
    # Cap working data independently of the release ledger generators. Large
    # above-LLC runs may be unsupported on this development-only command.
    if needs_geometry and (not 2 <= args.elements <= 1 << 20):
        raise Unsupported("development working set exceeds the small fixture bound")
    if args.llc_bytes is not None:
        if not needs_geometry:
            raise ValueError("target LLC applies only to CPU fixtures")
        cache_geometry(fixture, args.working_set, args.llc_bytes, args.elements)
    adapter = runpy.run_path(str(ROOT / ADAPTERS[fixture]))
    area = geometry(fixture, args.load, args.cache, args.working_set)
    order = ["fixed", "candidate"] if args.pair % 2 == 0 else ["candidate", "fixed"]
    pair_seed = next(block_seeds(args.master, args.pair, 1))
    hasher = hashlib.sha256()
    with args.binary.open("rb") as binary:
        for data in iter(lambda: binary.read(1 << 20), b""):
            hasher.update(data)
    binary_sha256 = hasher.hexdigest()
    for index, seed in enumerate(block_seeds(args.master, args.pair, args.blocks)):
        trace, script = prepare(args, adapter, area, seed, pair_seed)
        receipt = {
            "fixture": fixture,
            "load": args.load,
            "pair": args.pair,
            "arm": args.arm,
            "order": order,
            "block": index,
            "seed": seed,
            "ledger": trace,
            "ledger_sha256": digest(trace),
            "binary_sha256": binary_sha256,
            "control": {
                "cpu": args.cpu,
                "producer_cpu": args.producer_cpu,
                "cache": args.cache,
                "working_set": args.working_set,
                "pause_ns": args.pause_ns,
                "no_observers": args.no_observers,
                "timeout_control": args.timeout_control,
                "deadline_ns": args.deadline_ns,
                "target_llc_bytes": args.llc_bytes,
                "defer_trace_drain": args.defer_trace_drain,
            },
            "requested": {"mode": args.mode, "prefetch": args.prefetch},
        }
        if fixture in POLICIES:
            receipt["control"]["policy_evidence_version"] = 1
        if fixture == "shutdown":
            receipt["control"]["caller_affinity"] = sorted(os.sched_getaffinity(0))
        receipt["started_monotonic_ns"] = time.monotonic_ns()
        try:
            raw = replay(args, adapter, trace, script)
            receipt["raw"] = raw
            resources, status, effective = inspect_capture(
                fixture,
                adapter,
                trace,
                raw,
                receipt["control"],
                receipt["requested"],
            )
            rows = normalize(fixture, trace, raw)
            receipt.update(
                rows=rows, resources=resources, status=status, effective=effective
            )
            if fixture == "shutdown" and not raw["timed_out"]:
                receipt["quiescence_ns"] = raw["quiescent_ns"] - raw["seal_start_ns"]
        except Unsupported as error:
            receipt.update(status="unsupported", reason=str(error), rows=[])
        except (
            OSError,
            ValueError,
            KeyError,
            TypeError,
            subprocess.SubprocessError,
        ) as error:
            receipt.update(status="invalid-block", reason=str(error), rows=[])
        receipt["finished_monotonic_ns"] = time.monotonic_ns()
        if len(encode(receipt)) + 1 > area["max_record_bytes"]:
            raise ValueError("serialized block exceeds capture budget")
        yield receipt


def ledger_stream(args):
    """Generate the planned ledgers only; never launch native processes."""
    fixture = args.fixture
    uses_cache = fixture in CPU_CASES or fixture == "scan"
    if uses_cache != (
        args.cache is not None
        and args.working_set is not None
        and args.llc_bytes is not None
    ):
        raise ValueError(
            "planned CPU ledgers require explicit cache and working-set geometry"
        )
    if not uses_cache and any(
        value is not None
        for value in (args.cache, args.working_set, args.elements, args.llc_bytes)
    ):
        raise ValueError("cache and working-set geometry do not apply to this fixture")
    if not 0 <= args.pair < 16 or not 0 < args.deadline_ns <= 250_000_000:
        raise ValueError("pair or deadline is outside the planned bounds")
    adapter = runpy.run_path(str(ROOT / ADAPTERS[fixture]))
    area = geometry(fixture, args.load, args.cache, args.working_set)
    dimensions = (
        cache_geometry(fixture, args.working_set, args.llc_bytes, args.elements)
        if uses_cache
        else {}
    )
    args.elements = dimensions.get("elements")
    if not 0 <= args.start < args.start + args.blocks <= area["blocks_per_arm"]:
        raise ValueError("ledger batch would exceed the predeclared arm")
    pair_seed = next(block_seeds(args.master, args.pair, 1))
    for index, seed in enumerate(
        block_seeds(args.master, args.pair, args.start + args.blocks)
    ):
        if index < args.start:
            continue
        trace, _ = prepare(args, adapter, area, seed, pair_seed)
        yield {
            "fixture": fixture,
            "load": args.load,
            "cache": args.cache,
            "working_set": args.working_set,
            "pair": args.pair,
            "block": index,
            "seed": seed,
            "ledger": trace,
            "ledger_sha256": digest(trace),
            **dimensions,
        }


def verified_rows(fixture, stream, area, master, pair, llc_bytes=None):
    """Verify that published normalized rows still match the native capture."""
    adapter = runpy.run_path(str(ROOT / ADAPTERS[fixture]))
    pair_seed = next(block_seeds(master, pair, 1))
    for receipt in records(stream):
        if not (
            type(receipt["started_monotonic_ns"]) is int
            and type(receipt["finished_monotonic_ns"]) is int
            and receipt["started_monotonic_ns"] < receipt["finished_monotonic_ns"]
        ):
            raise ValueError("invalid native block wall clock")
        trace = receipt["ledger"]
        controls = receipt["control"]
        args = SimpleNamespace(
            fixture=fixture,
            load=area["load"],
            deadline_ns=controls["deadline_ns"],
            count=None if fixture in PRESSURE else len(trace["offers"]),
            cutoff_ns=(
                trace["cutoff_ns"] if "cutoff_ns" in trace else trace["window_ns"]
            ),
            elements=trace.get("buffer_elements", trace.get("table_elements")),
            timeout_control=controls["timeout_control"],
            no_observers=controls["no_observers"],
        )
        expected, _ = prepare(args, adapter, area, receipt["seed"], pair_seed)
        if digest(trace) != digest(expected):
            raise ValueError(
                "native ledger differs from its deterministic sample geometry"
            )
        if llc_bytes is not None:
            cache_geometry(fixture, area["working_set"], llc_bytes, args.elements)
            if controls.get("target_llc_bytes") != llc_bytes:
                raise ValueError("receipt does not bind the requested target LLC")
        raw = receipt.get("raw")
        if receipt["status"] == "invalid-block" and not receipt["rows"]:
            yield receipt
            continue
        if raw is None:
            if (
                receipt["status"] not in ("unsupported", "invalid-block")
                or receipt["rows"]
            ):
                raise ValueError("block claims outcomes without a native capture")
            yield receipt
            continue
        resources, status, effective = inspect_capture(
            fixture,
            adapter,
            trace,
            raw,
            controls,
            receipt["requested"],
        )
        if receipt["status"] != status:
            raise ValueError("receipt status contradicts native capture")
        if "resource_limits" in resources and "effective" not in receipt:
            raise ValueError("receipt omits its effective native policy")
        if "effective" in receipt and encode(receipt["effective"]) != encode(effective):
            raise ValueError("derived effective mode contradicts native capture")
        published_resources = receipt["resources"]
        added_limit = {"scan": "llc", "shutdown": "held_arena_bytes"}.get(fixture)
        if added_limit and added_limit in resources.get("resource_limits", {}):
            # Earlier receipts have the raw witness but no detached limit.
            # Always compare the rederived value between arms.
            published_limits = published_resources["resource_limits"]
            published_resources = published_resources | {
                "resource_limits": {
                    added_limit: resources["resource_limits"][added_limit],
                    **published_limits,
                }
            }
        if encode(published_resources) != encode(resources):
            if status != "trace-loss":
                raise ValueError("derived resource summary contradicts native capture")
            # Keep authoritative outcomes from a lossy block even if its
            # detached summary came from a different capture. Only the
            # rederived resource observations are usable.
            receipt["resource_summary_mismatch"] = True
        receipt["resources"] = resources
        receipt["effective"] = effective
        if receipt["rows"] != normalize(fixture, trace, raw):
            raise ValueError("normalized block outcomes do not match native capture")
        # A successful native admission return (or any later runtime stage)
        # bounds the acceptance time, even when the acceptance stamp was lost.
        if fixture == "scan" or fixture in CPU_CASES:
            for row, event in zip(receipt["rows"], raw["events"], strict=True):
                if row["acceptance_lost"]:
                    row["acceptance_upper_bound"] = min(
                        event[key]
                        for key in ("decision_ns", "start_ns", "finish_ns")
                        if event.get(key) is not None
                    )
        if fixture == "shutdown":
            expected = (
                None if raw["timed_out"] else raw["quiescent_ns"] - raw["seal_start_ns"]
            )
            if receipt.get("quiescence_ns") != expected:
                raise ValueError(
                    "quiescence observation differs from the native capture"
                )
        yield receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    dev = commands.add_parser("development")
    audit = commands.add_parser("audit")
    ledgers = commands.add_parser("ledgers")
    for command in (dev, audit, ledgers):
        command.add_argument("fixture", choices=COUNTS)
        command.add_argument("load", choices=LOADS)
        command.add_argument("--master", type=int, required=True)
        command.add_argument("--pair", type=int, required=True)
        command.add_argument("--blocks", type=int, required=True)
        command.add_argument("--cache", choices=("cold", "warm"))
        command.add_argument("--working-set", choices=("fits-llc", "exceeds-llc"))
        command.add_argument("--llc-bytes", type=int)
    dev.add_argument("binary", type=lambda value: Path(value).resolve())
    dev.add_argument("--cpu", type=int, required=True)
    dev.add_argument("--producer-cpu", type=int)
    dev.add_argument("--elements", type=int)
    dev.add_argument("--deadline-ns", type=int, required=True)
    dev.add_argument("--count", type=int)
    dev.add_argument("--cutoff-ns", type=int)
    dev.add_argument("--mode", required=True)
    dev.add_argument("--prefetch", choices=("demand", "next"))
    dev.add_argument("--arm", choices=("fixed", "candidate"), required=True)
    dev.add_argument("--pause-ns", type=int, default=0)
    dev.add_argument("--timeout-control", action="store_true")
    dev.add_argument("--no-observers", action="store_true")
    dev.add_argument("--defer-trace-drain", action="store_true")
    audit.add_argument("fixed", type=Path)
    audit.add_argument("candidate", type=Path)
    ledgers.add_argument("--elements", type=int)
    ledgers.add_argument("--deadline-ns", type=int, required=True)
    ledgers.add_argument("--start", type=int, default=0)
    ledgers.set_defaults(
        count=None, cutoff_ns=None, timeout_control=False, no_observers=False
    )
    args = parser.parse_args()
    try:
        if args.command == "development":
            invalid = False
            for receipt in development(args):
                print(encode(receipt), flush=True)
                invalid |= receipt["status"] != "captured"
            return int(invalid)
        if args.command == "ledgers":
            for entry in ledger_stream(args):
                print(encode(entry))
            return 0
        area = geometry(args.fixture, args.load, args.cache, args.working_set)
        with args.fixed.open("rb") as fixed, args.candidate.open("rb") as candidate:
            print(
                encode(
                    match_pair(
                        verified_rows(
                            args.fixture,
                            fixed,
                            area,
                            args.master,
                            args.pair,
                            args.llc_bytes,
                        ),
                        verified_rows(
                            args.fixture,
                            candidate,
                            area,
                            args.master,
                            args.pair,
                            args.llc_bytes,
                        ),
                        area,
                        args.master,
                        args.pair,
                        args.blocks,
                    )
                )
            )
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(str(error))
    return 0


if __name__ == "__main__":
    sys.exit(main())
