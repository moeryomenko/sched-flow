"""Execute selected frozen memory matrix cases and retain per-process evidence."""

import argparse
from fractions import Fraction
import hashlib
import os
from pathlib import Path
import random
import signal
import subprocess
import sys

from memory_sweep import ARRAYS, CHAINS, MAXIMUM_BYTES, MODES
from hardware import discover_topology
from profiling import (
    parse_native_capture,
    record_command,
    record_event_results,
    recorded_events,
    recording_failure,
)

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
    decode_json,
    file_digest,
    interrupt,
    launch,
    measurement_lock,
    native_command,
    read_native_capture,
    read_pinned,
    resource_snapshot,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric


CASE_FIELDS = ("kernel", "bytes", "seed", "rounds", "chains", "cpu")


def valid_case(case, affinity):
    prefetch = case.get("prefetch")
    optional_fields = {
        None: set(),
        "next": {"prefetch"},
        "lookahead": {"prefetch", "prefetch_distance"},
    }
    if not isinstance(prefetch, (str, type(None))) or prefetch not in optional_fields:
        return False
    if set(case) != set(CASE_FIELDS) | optional_fields[prefetch]:
        return False
    mode, size, seed, rounds, chains, cpu = (case[field] for field in CASE_FIELDS)
    if any(type(value) is not int for value in (size, seed, rounds, chains, cpu)):
        return False
    return (
        mode in ("chase", *MODES)
        and 4096 <= size <= MAXIMUM_BYTES // ARRAYS.get(mode, 1)
        and size % 4 == 0
        and 0 <= seed < 2**32
        and 1 <= rounds <= 1_000_000_000
        and chains in CHAINS
        and cpu in affinity
        and (mode == "chase" or (rounds == 1 and chains == 1))
        and (prefetch is None or mode == "chase")
        and (
            prefetch != "lookahead"
            or (
                type(case["prefetch_distance"]) is int
                and 0 < case["prefetch_distance"] < chains
            )
        )
    )


def validate_capture(case, capture):
    expected = {
        "schema_version": 1,
        "mode": case["kernel"],
        "data_bytes": case["bytes"],
        "timed_footprint_bytes": case["bytes"] * ARRAYS.get(case["kernel"], 1),
        "seed": case["seed"],
        "rounds": case["rounds"],
        "chains": case["chains"],
        "completed_access_units": (
            case["rounds"] * case["chains"]
            if case["kernel"] == "chase"
            else case["bytes"] // 4
        ),
    }
    if "prefetch" in case:
        expected["prefetch"] = case["prefetch"]
        expected["prefetch_distance"] = case.get("prefetch_distance", 0)
    elif "prefetch" in capture or "prefetch_distance" in capture:
        raise ValueError("unplanned prefetch profile")
    for key, value in expected.items():
        if type(capture.get(key)) is not type(value) or capture[key] != value:
            raise ValueError(f"capture does not match planned {key}")
    placement = capture["placement"]
    if (
        placement["affinity_verified"] is not True
        or placement["initial_cpu"] != case["cpu"]
        or placement["final_cpu"] != case["cpu"]
        or placement["observed_migrations"] != 0
    ):
        raise ValueError("capture did not verify placement")
    for key in ("wall_ns", "thread_cpu_ns", "minor_faults", "major_faults", "checksum"):
        if type(capture[key]) is not int or capture[key] < 0:
            raise ValueError(f"capture has invalid {key}")
    if capture["wall_ns"] == 0:
        raise ValueError("timer did not resolve the measurement")


def paired_results(attempts, indices, repeats, *, interference=False):
    observed = {
        (row.get("arm", row["case_index"]), row["repetition"]): Fraction(
            row["access_units"], row["wall_ns"]
        )
        for row in attempts
        if row["status"] == "PASS"
    }
    fixed, candidate = indices
    result = compare_metric(
        "throughput",
        [
            (observed.get((fixed, repeat)), observed.get((candidate, repeat)))
            for repeat in range(repeats)
        ],
    )
    return result | {
        "status": result["status"].upper(),
        "scope": "one independent fresh-process pair per repetition",
        "metric": (
            "shared-to-isolated-primary-throughput-ratio"
            if interference
            else "timed-access-unit-throughput-ratio"
        ),
        "fixed_case": fixed,
        "candidate_case": candidate,
    }


def validate_peer(case, capture, peer_cpu):
    peer = capture["peer"]
    peer_seed = case["seed"] ^ 0x9E3779B9
    fields = (
        "schema_version",
        "mode",
        "data_bytes",
        "timed_footprint_bytes",
        "chains",
        "rounds",
    )
    if "prefetch" in capture:
        fields += ("prefetch", "prefetch_distance")
    validate_capture(
        case | {"cpu": peer_cpu, "seed": peer_seed},
        {key: capture[key] for key in fields} | peer,
    )
    starts = [row["start_ns"] for row in (capture, peer)]
    if any(type(start) is not int or start < 0 for start in starts):
        raise ValueError("invalid timed start")
    overlap = max(
        0,
        min(capture["wall_ns"] + starts[0], peer["wall_ns"] + starts[1]) - max(starts),
    )
    if overlap == 0 or overlap != capture["overlap_ns"]:
        raise ValueError("worker measurement windows did not overlap as reported")
    return overlap


def decode_phase(raw):
    phase = raw["phase_counters"]
    if phase["wall_ns"] != raw["wall_ns"]:
        raise ValueError("phase counter and kernel durations differ")
    result = parse_native_capture(
        phase, scope="kernel-thread", useful_work=raw["completed_access_units"]
    )
    if result["status"] == "invalid":
        raise ValueError("invalid phase counter data")
    return result


def recording_receipt(events, cpus, path, stderr):
    observed = recorded_events(path) if path.exists() and path.stat().st_size else None
    diagnostics = stderr.read_text(errors="replace") if stderr.exists() else ""
    outcomes = record_event_results(events, observed, diagnostics)
    available = sum(row["status"] == "available" for row in outcomes)
    result = {
        "scope": "system-wide-selected-cpus",
        "cpus": cpus,
        "event_outcomes": outcomes,
        "retained_event_names": sorted(observed) if observed is not None else None,
        "status": (
            "available"
            if available == len(events)
            else "partial" if available else "unavailable"
        ),
    }
    if not available:
        result["reason"] = recording_failure(diagnostics)
    return result


def run_case(args, index, repeat, case, evidence, *, arm=None):
    suffix = f"-{arm}" if arm is not None else ""
    stem = f"case-{index:04}-repeat-{repeat:02}{suffix}"
    stdout = args.out / f"{stem}.json"
    stderr = args.out / f"{stem}.stderr"
    counters = args.out / f"{stem}.counters.json"
    recording = args.out / f"{stem}.perf.data"
    bind(args.binary, args.binary_sha256)
    argv = [str(args.binary), *(str(case[field]) for field in CASE_FIELDS)]
    if args.phase_counters:
        argv.append("--phase-counters")
    if args.peer_cpu is not None:
        argv.extend(("--peer-cpu", str(args.peer_cpu)))
    if case.get("prefetch") == "next":
        argv.append("--prefetch-next")
    elif case.get("prefetch") == "lookahead":
        argv.extend(("--prefetch-distance", str(case["prefetch_distance"])))
    if args.profiler:
        bind(args.profiler, args.profiler_sha256)
        argv = native_command(args.profiler, counters, argv)
    record_cpus = [case["cpu"]]
    if args.peer_cpu is not None:
        record_cpus.append(args.peer_cpu)
    if args.record_event:
        argv = record_command(recording, args.record_event, argv, cpus=record_cpus)
    receipt = {
        "case_index": index,
        "repetition": repeat,
        "workload_seed": case["seed"],
        "argv": argv,
        "status": "INVALID",
        "before": resource_snapshot(),
    }
    if arm is not None:
        receipt["arm"] = arm
    evidence["attempts"].append(receipt)
    try:
        code = launch(
            argv,
            stdout,
            stderr,
            180,
            env=os.environ | {"LC_ALL": "C"} if args.record_event else None,
        )
        receipt["exit_code"] = code
        if args.record_event:
            receipt["recording"] = recording_receipt(
                args.record_event, record_cpus, recording, stderr
            )
            if code != 0 and not stdout.stat().st_size:
                reason = receipt["recording"].get("reason")
                if reason in (
                    "permission-denied",
                    "unsupported-event-scope",
                    "event-open-invalid-argument",
                ):
                    receipt.update(status="UNSUPPORTED", reason=reason)
                    return
        if code == 2:
            receipt.update(
                status="UNSUPPORTED", reason="workload-placement-unavailable"
            )
            return
        if code != 0:
            raise ValueError(f"memory kernel exited {code}")
        raw = decode_json(stdout.read_bytes())
        validate_capture(case, raw)
        if args.peer_cpu is not None:
            receipt["overlap_ns"] = validate_peer(case, raw, args.peer_cpu)
            peer = raw["peer"]
            receipt["peer"] = {
                "cpu": args.peer_cpu,
                "wall_ns": peer["wall_ns"],
                "thread_cpu_ns": peer["thread_cpu_ns"],
                "access_units": peer["completed_access_units"],
            }
        if args.phase_counters:
            receipt["phase_counters"] = decode_phase(raw)
            if args.peer_cpu is not None:
                receipt["peer"]["phase_counters"] = decode_phase(raw["peer"])
        receipt.update(
            status="PASS",
            wall_ns=raw["wall_ns"],
            thread_cpu_ns=raw["thread_cpu_ns"],
            access_units=raw["completed_access_units"],
            checksum=raw["checksum"],
        )
        if arm == "shared":
            duration = min(raw["wall_ns"], raw["peer"]["wall_ns"])
            if receipt["overlap_ns"] * 10 < duration * 9:
                receipt.update(status="INVALID", reason="insufficient-worker-overlap")
    finally:
        receipt["after"] = resource_snapshot()
        for key, path in (
            ("capture", stdout),
            ("stderr", stderr),
            ("counter_artifact", counters),
            ("recording_artifact", recording),
        ):
            if path.exists():
                receipt[key] = {"path": path.name, "sha256": file_digest(path)}
        if args.profiler:
            # Whole-command counters include initialization and the oracle;
            # timed-loop access counts have a different scope.
            receipt["hardware_counters"] = read_native_capture(counters)


def execute(args, evidence):
    with measurement_lock(args.lock) as lock:
        raw = read_pinned(args.plan, args.plan_sha256)
        plan = decode_json(raw)
        if type(plan["schema_version"]) is not int or plan["schema_version"] != 1:
            raise ValueError("unsupported memory plan schema")
        environment = stable_environment()
        affinity = environment["cpu_scope"]["effective_cpus"]["value"]
        if len(set(args.case)) != len(args.case):
            raise ValueError("duplicate case index")
        selected = {}
        for index in args.case:
            if not 0 <= index < len(plan["cases"]):
                raise ValueError("case index out of range")
            case = plan["cases"][index]
            if not valid_case(case, affinity):
                raise ValueError(f"invalid or unavailable case {index}")
            selected[index] = case
        cpus = {case["cpu"] for case in selected.values()}
        if len(cpus) != 1:
            raise ValueError("the plan must describe one selected CPU")
        if args.peer_cpu is not None and (
            args.peer_cpu not in affinity or args.peer_cpu in cpus
        ):
            raise ValueError("peer must be a distinct permitted logical CPU")
        topology = {row["cpu"]: row for row in discover_topology(Path("/"), affinity)}
        observed = topology[next(iter(cpus))]
        if observed["caches"] != plan["cache_topology"]:
            raise ValueError("effective cache topology differs from the frozen plan")
        (args.out / "matrix.json").write_bytes(raw)
        evidence.update(
            environment=environment,
            lock=lock,
            plan_sha256=hashlib.sha256(raw).hexdigest(),
            planned_topology_sha256=plan["topology_sha256"],
            observed_cpu_topology=observed,
            binary_sha256=args.binary_sha256,
            profiler_sha256=args.profiler_sha256,
            order_seed=args.order_seed,
            peer_cpu=args.peer_cpu,
        )
        if args.peer_cpu is not None:
            evidence["observed_peer_topology"] = topology[args.peer_cpu]
        interference = args.paired and args.peer_cpu is not None
        arms = (
            {name: args.case[0] for name in ("isolated", "shared")}
            if interference
            else {index: index for index in selected}
        )
        order = list(arms)
        rng = random.Random(args.order_seed)

        def capture_arm(arm, repetition, evidence):
            index = arms[arm]
            case = selected[index]
            if args.paired and repetition >= 0:
                case = case | {"seed": case["seed"] + repetition + 1}
            execution = args
            if interference and arm == "isolated":
                execution = argparse.Namespace(**(vars(args) | {"peer_cpu": None}))
            run_case(
                execution,
                index,
                repetition,
                case,
                evidence,
                arm=arm if interference else None,
            )

        if args.paired:
            fixed, candidate = (selected[arms[arm]] for arm in order)
            matching = ("kernel", "bytes", "seed", "cpu")
            fixed_policy = (fixed.get("prefetch"), fixed.get("prefetch_distance"))
            candidate_policy = (
                candidate.get("prefetch"),
                candidate.get("prefetch_distance"),
            )
            prefetch_contrast = fixed_policy != candidate_policy
            if (
                fixed["kernel"] != "chase"
                or any(fixed[key] != candidate[key] for key in matching)
                or (
                    not interference
                    and ((fixed["chains"] == candidate["chains"]) != prefetch_contrast)
                )
                or fixed["chains"] * fixed["rounds"]
                != candidate["chains"] * candidate["rounds"]
                or fixed["rounds"] % (fixed["bytes"] // 4) == 0
                or candidate["rounds"] % (candidate["bytes"] // 4) == 0
                or fixed["seed"] + args.repetitions >= 2**32
            ):
                raise ValueError(
                    "paired cases must match chase footprint, seed, CPU and access count, with nontrivial endpoints and one changed factor"
                )
            rng.shuffle(order)
            evidence["paired_design"] = {
                "arms": arms,
                "contrast": (
                    "prefetch"
                    if prefetch_contrast
                    else "peer" if interference else "chains"
                ),
                "minimum_throughput_ratio": str(GUARDRAILS["throughput"][1]),
                "repetitions": args.repetitions,
                "first_order": order.copy(),
                "evaluation_seed_start": fixed["seed"] + 1,
                "qualification_seed": fixed["seed"],
            }
            if interference:
                evidence["paired_design"].update(
                    peer_cpu=args.peer_cpu,
                    minimum_shorter_worker_overlap_ratio="9/10",
                )
            write_json(args.out / "paired-design.json", evidence["paired_design"])
            evidence["qualification_attempts"] = []
            preflight = {"attempts": evidence["qualification_attempts"]}
            for arm in order:
                if stable_environment() != environment:
                    raise ValueError("execution environment drifted")
                capture_arm(arm, -1, preflight)
            if any(row["status"] == "INVALID" for row in preflight["attempts"]):
                return "INVALID"
            if any(row["status"] == "UNSUPPORTED" for row in preflight["attempts"]):
                return "UNSUPPORTED"
            if (
                prefetch_contrast
                and len({row["checksum"] for row in preflight["attempts"]}) != 1
            ):
                raise ValueError("qualified prefetch arms produced different endpoints")
        for repeat in range(args.repetitions):
            if not args.paired:
                rng.shuffle(order)
            run_order = order[::-1] if args.paired and repeat % 2 else order
            for arm in run_order:
                if stable_environment() != environment:
                    raise ValueError("execution environment drifted")
                capture_arm(arm, repeat, evidence)
                if stable_environment() != environment:
                    evidence["attempts"][-1]["status"] = "INVALID"
                    raise ValueError("execution environment drifted")
            if args.paired and prefetch_contrast:
                rows = evidence["attempts"][-len(arms) :]
                checksums = {row["checksum"] for row in rows if row["status"] == "PASS"}
                if len(checksums) > 1:
                    for row in rows:
                        row.update(
                            status="INVALID", reason="prefetch endpoint mismatch"
                        )
        if args.paired:
            evidence["statistical_evaluation"] = paired_results(
                evidence["attempts"],
                list(arms),
                args.repetitions,
                interference=interference,
            )
        if any(row["status"] == "INVALID" for row in evidence["attempts"]):
            return "INVALID"
        return (
            "PASS"
            if all(row["status"] == "PASS" for row in evidence["attempts"])
            else "UNSUPPORTED"
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--plan-sha256", required=True)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--case", type=int, action="append", required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement", "diagnostic"), required=True
    )
    parser.add_argument("--repetitions", type=int, default=1)
    parser.add_argument("--order-seed", type=int, default=44)
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    parser.add_argument("--profiler", type=Path)
    parser.add_argument("--profiler-sha256")
    parser.add_argument("--phase-counters", action="store_true")
    parser.add_argument("--paired", action="store_true")
    parser.add_argument("--peer-cpu", type=int)
    parser.add_argument("--record-event", action="append", default=[])
    args = parser.parse_args()
    if not 1 <= args.repetitions <= 32 or not args.lock.is_absolute():
        parser.error("repetitions must be 1–32 and the host lock path must be absolute")
    if bool(args.profiler) != bool(args.profiler_sha256) or (
        args.profiler and args.mode != "diagnostic"
    ):
        parser.error("a pinned profiler is available only in diagnostic mode")
    if args.phase_counters and (args.mode != "diagnostic" or args.profiler):
        parser.error("phase counters require diagnostic mode without a second profiler")
    if args.record_event and (
        args.mode != "diagnostic"
        or args.phase_counters
        or args.profiler
        or len(set(args.record_event)) != len(args.record_event)
    ):
        parser.error(
            "unique perf record events require diagnostic mode without a second profiler"
        )
    if args.paired and (
        args.mode != "measurement"
        or len(args.case) != (1 if args.peer_cpu is not None else 2)
        or args.repetitions < 6
        or args.repetitions % 2
    ):
        parser.error(
            "paired mode requires two cases or one case with a peer, and an even 6–32 measurement repetitions"
        )
    args.binary = args.binary.resolve(strict=True)
    args.out = args.out.resolve()
    args.out.mkdir()
    signal.signal(signal.SIGTERM, interrupt)
    evidence = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "attempts": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        evidence["status"] = execute(args, evidence)
    except BlockingIOError:
        evidence.update(status="NOT_RUN", reason="host measurement lock busy")
    except (
        OSError,
        KeyError,
        TypeError,
        ValueError,
        subprocess.SubprocessError,
        KeyboardInterrupt,
    ) as error:
        evidence.update(status="INVALID", reason=str(error) or "interrupted")
    finally:
        write_json(args.out / "evidence.json", evidence, default=float)
    return 0 if evidence["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
