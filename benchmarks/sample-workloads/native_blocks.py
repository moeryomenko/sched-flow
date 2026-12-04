"""Replay up to three short native development blocks or audit paired streams."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import time
from types import SimpleNamespace

from sample_accounting import digest, encode, match_pair, records
from sample_design import (
    COUNTS,
    LOADS,
    MAX_RECORD_BYTES,
    PRESSURE,
    block_seeds,
    geometry,
)


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from evaluate import read_json, validate_accounted_run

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
        if result.returncode == 2 or any(
            tag in detail
            for tag in (
                "native_status=1 ",
                "native_status=13 ",
                "native_status=38 ",
                "native=1 ",
                "native=13 ",
                "native=38 ",
                "not supported",
                "Operation not permitted",
                "unsupported scan",
            )
        ):
            raise Unsupported(detail)
        raise ValueError(f"native replay failed: {detail}")
    if len(result.stdout) > MAX_RECORD_BYTES:
        raise ValueError("native block exceeds the capture bound")
    return read_json(result.stdout)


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
        cap = raw["retention_cap_bytes"]
        mapped = raw["mapping_cap_bytes"]
        if (
            raw["peak_charge_bytes"] > cap
            or samples[-1]["retained_bytes"]
            or samples[-1]["mapped_bytes"]
            or any(
                row["retained_bytes"] + row["reserved_bytes"] > cap
                or not 0 <= row["mapped_bytes"] <= mapped
                or (
                    row["resident_bytes"] is not None
                    and not 0 <= row["resident_bytes"] <= row["mapped_bytes"]
                )
                for row in samples
            )
        ):
            raise ValueError("memory sample exceeds budget or leaks a lease/mapping")
        return {
            "retained_peak_exact_bytes": raw["peak_retained_bytes"],
            "mapping_exact_bytes": mapped,
            "resident_peak_sampled_bytes": max(
                (
                    r["resident_bytes"]
                    for r in samples
                    if r["resident_bytes"] is not None
                ),
                default=None,
            ),
            "rss_incremental_sampled_bytes": raw[
                "incremental_sampled_process_rss_bytes"
            ],
            "reclaim_compaction_scope": "host-read-only-context",
            "pmu_scope": "sampler-thread; missing counters stay null",
            "actual_dram_traffic_bytes": None,
        }
    if fixture == "cancel":
        return {
            "retained_at_stop_peak_sampled_bytes": max(
                (item.get("retained_at_stop_bytes", 0) for item in raw["stops"]),
                default=0,
            ),
            "cancel_acknowledgement_ns": None,
        }
    return {
        "retained_peak_exact_bytes": raw["reclamation"]["bytes_after_join"],
        "retained_after_reclaim_bytes": raw["reclamation"]["bytes_after_reclaim"],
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
    return trace, None


def replay(args, adapter, trace, script):
    fixture = args.fixture
    resources = {}
    status = "captured"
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
            raw = adapter["replay"](native_args, trace)
        except adapter["Unsupported"] as error:
            raise Unsupported(str(error)) from error
        adapter["reconcile"](trace, raw)
        resources = raw["resources"] | {"incremental_rss_bytes": None}
    elif fixture == "scan":
        llc = scan_placement(args.cpu, args.working_set, 4 * args.elements)
        raw = native(args.binary, (args.cpu, args.cache, llc["line_bytes"]), script)
        validate_accounted_run(trace, raw)
        if raw["cache_preparation"]["mode"] != args.cache:
            raise ValueError("scan did not exercise the requested cache preparation")
        raw["llc"] = llc
        resources = raw["resources"] | {"incremental_rss_bytes": None}
    elif fixture in PRESSURE:
        raw = native(args.binary, (args.cpu,), script)
        adapter["reconcile"](trace, raw)
        resources = pressure_resources(fixture, raw) | {
            "process_lifetime_usage": raw["process_lifetime_usage"]
        }
        if raw.get("timed_out"):
            status = "partial-shutdown"
        if args.no_observers or (
            fixture == "memory"
            and any(
                resources[name] is None
                for name in (
                    "resident_peak_sampled_bytes",
                    "rss_incremental_sampled_bytes",
                )
            )
        ):
            status = "required-observations-unavailable"
    else:
        raw = adapter["replay"](
            encode(trace).encode(), args.binary, args.mode, args.cpu
        )
        resources = raw["process_lifetime_usage"] | {"incremental_rss_bytes": None}
        if fixture == "tcp" and raw["fallback"]:
            status = "backend-fallback"
    if raw.get("lost_records") not in (0, None):
        status = "trace-loss"
    return raw, resources, status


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
        or (fixture == "scan" and args.mode != "observe")
        or (fixture == "file" and args.mode not in ("fixed", "repeat"))
        or (fixture == "tcp" and args.mode not in ("one-shot", "multishot"))
        or (fixture in PRESSURE and args.mode != fixture)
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
    ):
        raise Unsupported(
            "requested fixture/mode or development control is unavailable"
        )
    # Cap working data independently of the release ledger generators. Large
    # above-LLC runs may be unsupported on this development-only command.
    if needs_geometry and (not 2 <= args.elements <= 1 << 20):
        raise Unsupported("development working set exceeds the small fixture bound")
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
            },
            "requested": {"mode": args.mode, "prefetch": args.prefetch},
        }
        receipt["started_monotonic_ns"] = time.monotonic_ns()
        try:
            raw, resources, status = replay(args, adapter, trace, script)
            receipt["raw"] = raw
            rows = normalize(fixture, trace, raw)
            receipt.update(rows=rows, resources=resources, status=status)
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
        and args.elements is not None
    ):
        raise ValueError(
            "planned CPU ledgers require explicit cache and working-set geometry"
        )
    if not uses_cache and any(
        value is not None for value in (args.cache, args.working_set, args.elements)
    ):
        raise ValueError("cache and working-set geometry do not apply to this fixture")
    if not 0 <= args.pair < 16 or not 0 < args.deadline_ns <= 250_000_000:
        raise ValueError("pair or deadline is outside the planned bounds")
    adapter = runpy.run_path(str(ROOT / ADAPTERS[fixture]))
    area = geometry(fixture, args.load, args.cache, args.working_set)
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
        }


def verified_rows(fixture, stream, area, master, pair):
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
            cutoff_ns=trace["cutoff_ns"]
            if "cutoff_ns" in trace
            else trace["window_ns"],
            elements=trace.get("buffer_elements", trace.get("table_elements")),
            timeout_control=controls["timeout_control"],
            no_observers=controls["no_observers"],
        )
        expected, _ = prepare(args, adapter, area, receipt["seed"], pair_seed)
        if digest(trace) != digest(expected):
            raise ValueError(
                "native ledger differs from its deterministic sample geometry"
            )
        raw = receipt.get("raw")
        if receipt["status"] == "invalid-block" and not receipt["rows"]:
            yield receipt
            continue
        if raw is None:
            if receipt["status"] == "captured" or receipt["rows"]:
                raise ValueError("block claims outcomes without a native capture")
            yield receipt
            continue
        if fixture in CPU_CASES or fixture in PRESSURE:
            adapter["reconcile"](trace, raw)
        elif fixture == "scan":
            validate_accounted_run(trace, raw)
        else:
            adapter["check_native_offers"](trace, raw["offers"])
            adapter["reconcile"](trace, raw["offers"])
            adapter[f"{fixture}_delays"](raw)
        if receipt["rows"] != normalize(fixture, trace, raw):
            raise ValueError("normalized block outcomes do not match native capture")
        if receipt["status"] == "captured" and (
            raw.get("lost_records") not in (0, None)
            or raw.get("fallback") is True
            or raw.get("timed_out") is True
        ):
            raise ValueError("native loss, fallback or timeout marked as a valid block")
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
                            args.fixture, fixed, area, args.master, args.pair
                        ),
                        verified_rows(
                            args.fixture, candidate, area, args.master, args.pair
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
