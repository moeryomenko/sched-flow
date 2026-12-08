"""Run randomized PERF-OBS-01 process pairs and retain every receipt."""

import argparse
import copy
import hashlib
import json
import math
import os
import platform
import random
import shutil
import statistics
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

DRIVER = Path(__file__).with_name("cpu_workloads.py")
ANALYZER = Path(__file__).with_name("producer_timing.py")
TRACE_EVENTS = (
    "sched:sched_wakeup",
    "sched:sched_switch",
    "sched:sched_waking",
    "sched:sched_process_exit",
)
SCHEDULES = ("sparse", "periodic", "bursty", "saturated")


def apply_schedule(fixture, schedule):
    """Return a fixture with a named open-loop arrival shape."""
    if schedule not in SCHEDULES:
        raise ValueError(f"unknown schedule: {schedule}")
    result = copy.deepcopy(fixture)
    if schedule == "sparse":
        period = 8_000_000
        offsets = [index * period for index in range(len(result["offers"]))]
    elif schedule == "periodic":
        period = 1_000_000
        offsets = [index * period for index in range(len(result["offers"]))]
    elif schedule == "bursty":
        offsets = [
            (index // 4) * 8_000_000 + (index % 4) * 100_000
            for index in range(len(result["offers"]))
        ]
    else:
        offsets = [0] * len(result["offers"])

    for offer, offset in zip(result["offers"], offsets, strict=True):
        duration = offer["deadline_ns"] - offer["offer_ns"]
        offer["offer_ns"] = offset
        offer["deadline_ns"] = offset + duration
    if offsets and offsets[-1] >= result["window_ns"]:
        raise ValueError("schedule places an offer outside the fixture window")
    result["schedule"] = schedule
    result["schedule_offsets_ns"] = offsets
    return result


def summarize_samples(values):
    """Return nearest-rank latency tails without hiding small sample counts."""
    ordered = sorted(values)
    if not ordered:
        return {
            "n": 0,
            "p50": None,
            "p95": None,
            "p99": None,
            "p99_9": None,
            "max": None,
            "above_250us": None,
        }

    def percentile(percent):
        return ordered[max(0, math.ceil(percent * len(ordered)) - 1)]

    return {
        "n": len(ordered),
        "p50": percentile(0.50),
        "p95": percentile(0.95),
        "p99": percentile(0.99),
        "p99_9": percentile(0.999),
        "max": ordered[-1],
        "above_250us": sum(value > 250_000 for value in ordered) / len(ordered),
    }


def topology_snapshot(cpus):
    root = Path("/sys/devices/system/cpu")
    result = {"effective_cpus": sorted(os.sched_getaffinity(0)), "selected": {}}
    for cpu in sorted(set(cpus)):
        entry = {}
        for key, path in {
            "siblings": root / f"cpu{cpu}/topology/thread_siblings_list",
            "governor": root / f"cpu{cpu}/cpufreq/scaling_governor",
            "frequency_khz": root / f"cpu{cpu}/cpufreq/scaling_cur_freq",
            "minimum_khz": root / f"cpu{cpu}/cpufreq/scaling_min_freq",
            "maximum_khz": root / f"cpu{cpu}/cpufreq/scaling_max_freq",
        }.items():
            try:
                value = path.read_text().strip()
                entry[key] = int(value) if key.endswith("_khz") else value
            except OSError:
                entry[key] = None
        idle = []
        for state in sorted((root / f"cpu{cpu}/cpuidle").glob("state*")):
            item = {}
            for field in ("name", "latency", "disable"):
                try:
                    item[field] = (state / field).read_text().strip()
                except OSError:
                    item[field] = None
            idle.append(item)
        entry["idle_states"] = idle
        result["selected"][str(cpu)] = entry

    irq_affinity = {}
    for item in Path("/proc/irq").glob("*/smp_affinity_list"):
        try:
            irq_affinity[item.parent.name] = item.read_text().strip()
        except OSError:
            continue
    result["irq_affinity_lists"] = irq_affinity
    result["kernel"] = platform.release()
    result["machine"] = platform.machine()
    result["smt_control"] = _read("/sys/devices/system/cpu/smt/control")
    result["loadavg"] = _read("/proc/loadavg")
    result["cpu_stat"] = _read("/proc/stat")
    result["cpu_pressure"] = _read("/proc/pressure/cpu")
    result["thermal"] = {
        str(path): _read(path)
        for pattern in (
            "/sys/class/thermal/thermal_zone*/temp",
            "/sys/class/hwmon/hwmon*/temp*_input",
        )
        for path in Path("/").glob(pattern.lstrip("/"))
    }
    cgroup = _read("/proc/self/cgroup")
    if cgroup:
        relative = cgroup.strip().split(":")[-1].lstrip("/")
        base = Path("/sys/fs/cgroup") / relative
        result["cgroup"] = {
            name: _read(base / name)
            for name in ("cpu.max", "cpu.stat", "cpuset.cpus.effective")
        }
    return result


def _read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def _run(command, environment, timeout=40, timer_slack_ns=None):
    preexec_fn = None
    if timer_slack_ns is not None:

        def set_timer_slack():
            import ctypes

            libc = ctypes.CDLL(None, use_errno=True)
            if libc.prctl(29, timer_slack_ns, 0, 0, 0) != 0:
                error = ctypes.get_errno()
                raise OSError(error, os.strerror(error))

        preexec_fn = set_timer_slack
    try:
        result = subprocess.run(
            command,
            capture_output=True,
            text=True,
            env=environment,
            timeout=timeout,
            preexec_fn=preexec_fn,
        )
        return {
            "returncode": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
    except (OSError, subprocess.TimeoutExpired) as error:
        return {
            "returncode": None,
            "stdout": getattr(error, "stdout", "") or "",
            "stderr": getattr(error, "stderr", "") or str(error),
            "error": type(error).__name__,
        }


def _run_probe(binary, mode, input_text, environment, timer_slack_ns):
    preexec_fn = None
    if timer_slack_ns is not None:

        def set_timer_slack():
            import ctypes

            libc = ctypes.CDLL(None, use_errno=True)
            if libc.prctl(29, timer_slack_ns, 0, 0, 0) != 0:
                error = ctypes.get_errno()
                raise OSError(error, os.strerror(error))

        preexec_fn = set_timer_slack
    try:
        result = subprocess.run(
            [str(binary), mode],
            input=input_text,
            capture_output=True,
            text=True,
            env=environment,
            timeout=40,
            preexec_fn=preexec_fn,
        )
        return {
            "returncode": result.returncode,
            "stdout": result.stdout,
            "stderr": result.stderr,
        }
    except (OSError, subprocess.TimeoutExpired) as error:
        return {
            "returncode": None,
            "stdout": "",
            "stderr": str(error),
            "error": type(error).__name__,
        }


def _replay_command(args, fixture_path, trace_path=None):
    command = [
        sys.executable,
        "-B",
        str(DRIVER),
        "replay",
        str(fixture_path),
        str(args.binary.resolve()),
        "--cache",
        args.cache,
        "--load",
        args.load,
        "--prefetch",
        args.prefetch,
        "--admission",
        args.admission,
        "--size",
        args.size,
    ]
    for name in ("cpu", "producer_cpu", "sibling_cpu"):
        value = getattr(args, name)
        if value is not None:
            command.extend(("--" + name.replace("_", "-"), str(value)))
    if trace_path is None:
        return command
    perf = shutil.which("perf")
    if perf is None:
        raise ValueError("perf executable is unavailable")
    return [
        perf,
        "record",
        "-a",
        "--clockid",
        "mono",
        "-o",
        str(trace_path),
        *sum((("-e", event) for event in TRACE_EVENTS), ()),
        "--",
        *command,
    ]


def _metric(receipt, fixture, diagnostic):
    expected = [offer["id"] for offer in fixture["offers"]]
    events = receipt["events"]
    if [event["id"] for event in events] != expected:
        raise ValueError("receipt offer identities/order differ from fixture")
    submitted = [event for event in events if "submit_ns" in event]
    lag_samples = [
        event["submit_ns"] - offer["offer_ns"]
        for event, offer in zip(events, fixture["offers"], strict=True)
        if "submit_ns" in event
    ]
    completions = [
        event["finish_ns"] - offer["offer_ns"]
        for event, offer in zip(events, fixture["offers"], strict=True)
        if "finish_ns" in event
    ]
    metadata = next(
        (
            line.split(",")
            for line in diagnostic.splitlines()
            if line.startswith("producer_diag_meta,")
        ),
        None,
    )
    producer_cpu = None
    timer_slack = None
    context_switches = None
    cpu_sample = next(
        (
            line.split(",")
            for line in diagnostic.splitlines()
            if line.startswith("producer_diag_cpu_sample,")
        ),
        None,
    )
    if cpu_sample is not None and len(cpu_sample) == 3:
        start_cpu, finish_cpu = map(int, cpu_sample[1:])
        if start_cpu >= 0 and finish_cpu >= start_cpu:
            producer_cpu = finish_cpu - start_cpu
    if metadata is not None:
        if len(metadata) not in (17, 19) or metadata[16] != "1":
            raise ValueError("invalid producer diagnostic metadata")
        timer_slack = int(metadata[13])
        producer_cpu = int(metadata[15]) - int(metadata[14])
    switch_record = next(
        (
            line.split(",")
            for line in diagnostic.splitlines()
            if line.startswith("producer_diag_context_switches,")
        ),
        None,
    )
    if switch_record is not None and min(map(int, switch_record[1:])) >= 0:
        context_switches = (int(switch_record[3]) - int(switch_record[1])) + (
            int(switch_record[4]) - int(switch_record[2])
        )
    schedstat_record = next(
        (
            line.split(",")
            for line in diagnostic.splitlines()
            if line.startswith("producer_diag_schedstat,")
        ),
        None,
    )
    schedstat = None
    if schedstat_record is not None and min(map(int, schedstat_record[1:])) >= 0:
        schedstat = {
            "runtime_ns": int(schedstat_record[4]) - int(schedstat_record[1]),
            "runnable_ns": int(schedstat_record[5]) - int(schedstat_record[2]),
            "timeslices": int(schedstat_record[6]) - int(schedstat_record[3]),
        }
    return {
        "producer_lag_ns": summarize_samples(lag_samples),
        "producer_lag_samples_ns": lag_samples,
        "planned_to_completion_ns": summarize_samples(completions),
        "planned_to_completion_samples_ns": completions,
        "producer_thread_cpu_ns": producer_cpu,
        "timer_slack_ns": timer_slack,
        "context_switches": context_switches,
        "schedstat": schedstat,
        "submitted": len(submitted),
        "missed_offers": len(events) - len(submitted),
        "rejected": receipt["runtime_counts"]["rejected"],
        "accepted": receipt["runtime_counts"]["accepted"],
        "completed": receipt["runtime_counts"]["delivered"],
        "worker_cpu_ns": receipt["resources"]["pre_serialization_cpu_ns"],
        "migrations": sum(
            place["observed_migrations"]
            for place in receipt["placement"].values()
            if isinstance(place, dict) and "observed_migrations" in place
        ),
        "capture_gate_pass": receipt.get("capture_gate_pass") is True,
    }


def _percentile(samples, index):
    values = sorted(samples)
    return values[max(0, math.ceil(index * len(values)) - 1)] if values else None


def _paired_interval(values, rng):
    if len(values) < 30:
        return None
    samples = sorted(
        statistics.mean(rng.choices(values, k=len(values))) for _ in range(10_000)
    )
    return [samples[249], samples[9749]]


def runtime_outcome_audit(attempts):
    """Count process pairs whose runtime outcomes match across arms."""
    comparisons = [
        pair["equal_outcome_counts"]
        for pair in attempts
        if "equal_outcome_counts" in pair
    ]
    if not comparisons:
        return {"applicable": False, "compared_pairs": 0, "mismatched_pairs": None}
    mismatch_fields = {
        field: sum(not result[field] for result in comparisons)
        for field in ("submitted", "accepted", "rejected", "completed")
    }
    return {
        "applicable": True,
        "compared_pairs": len(comparisons),
        "equal_pairs": sum(all(result.values()) for result in comparisons),
        "mismatched_pairs": sum(not all(result.values()) for result in comparisons),
        "mismatch_fields": mismatch_fields,
    }


def comparison_arms(comparison, arm, spin_ns, timer_slack_ns, prefetch):
    arms = {
        "instrumentation": [
            ("on", "sleep-until", True, False, timer_slack_ns, prefetch),
            ("off", "sleep-until", False, False, timer_slack_ns, prefetch),
        ],
        "pacing": [
            ("candidate", arm, True, False, timer_slack_ns, prefetch),
            ("baseline", "sleep-until", True, False, timer_slack_ns, prefetch),
        ],
        "tracing": [
            ("traced", "sleep-until", True, True, timer_slack_ns, prefetch),
            ("untraced", "sleep-until", True, False, timer_slack_ns, prefetch),
        ],
        "timer-slack": [
            ("one-ns", "sleep-until", True, False, 1, prefetch),
            ("default", "sleep-until", True, False, None, prefetch),
        ],
        "prefetch": [
            ("next", "sleep-until", True, False, timer_slack_ns, "next"),
            ("demand", "sleep-until", True, False, timer_slack_ns, "demand"),
        ],
        "measurement": [
            ("timer-only", "timer-only", True, False, timer_slack_ns, prefetch),
            (
                "descriptor-only",
                "descriptor-only",
                True,
                False,
                timer_slack_ns,
                prefetch,
            ),
            ("full-runtime", "sleep-until", True, False, timer_slack_ns, prefetch),
        ],
    }
    if comparison == "pacing" and arm == "hybrid" and spin_ns is None:
        raise ValueError("hybrid comparison requires a spin window")
    if comparison not in arms:
        raise ValueError(f"unknown comparison: {comparison}")
    return arms[comparison]


def resolve_placement(args):
    from cpu_workloads import topology

    if args.placement == "busy-sibling":
        if args.load != "none":
            raise ValueError("busy-sibling placement selects its own sibling load")
        args.load = "sibling-ts"
    elif args.placement == "equal-capacity":
        if args.load != "none":
            raise ValueError("equal-capacity placement selects its own parked sibling")
        args.load = "parked"
    elif args.placement == "reserved-core" and args.load != "none":
        raise ValueError("reserved-core placement cannot include sibling load")
    selected = topology(
        args.cpu,
        args.producer_cpu,
        args.sibling_cpu,
        args.load in ("parked", "sibling-ts"),
    )
    args.cpu = selected["foreground_cpu"]
    args.producer_cpu = selected["producer_cpu"]
    args.sibling_cpu = selected["sibling_cpu"]
    return selected


def _write_csv(path, text):
    path.write_text(text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--probe-binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--pairs", type=int, default=30)
    parser.add_argument(
        "--phase",
        choices=("pilot", "held-out", "qualification"),
        default="qualification",
    )
    parser.add_argument("--seed", type=int, default=817301)
    parser.add_argument(
        "--comparison",
        choices=(
            "instrumentation",
            "pacing",
            "tracing",
            "timer-slack",
            "prefetch",
            "measurement",
        ),
        default="instrumentation",
    )
    parser.add_argument(
        "--arm",
        choices=("clock-nanosleep", "hybrid", "spin-only"),
        default="clock-nanosleep",
    )
    parser.add_argument("--spin-ns", type=int)
    parser.add_argument("--schedule", choices=SCHEDULES, default="sparse")
    parser.add_argument(
        "--workload", choices=("ts", "chase", "mixed", "affine-chase"), default="mixed"
    )
    parser.add_argument("--count", type=int, default=8)
    parser.add_argument("--spacing-ns", type=int, default=8_000_000)
    parser.add_argument("--window-ns", type=int, default=80_000_000)
    parser.add_argument("--cache", choices=("warm", "cold"), default="warm")
    parser.add_argument(
        "--load", choices=("none", "parked", "sibling-ts"), default="none"
    )
    parser.add_argument(
        "--placement",
        choices=("original", "busy-sibling", "reserved-core", "equal-capacity"),
        default="original",
    )
    parser.add_argument("--prefetch", choices=("demand", "next"), default="demand")
    parser.add_argument("--admission", choices=("observe", "fixed"), default="observe")
    parser.add_argument(
        "--size", choices=("fits-llc", "exceeds-llc"), default="fits-llc"
    )
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--producer-cpu", type=int)
    parser.add_argument("--sibling-cpu", type=int)
    parser.add_argument("--timer-slack-ns", type=int)
    parser.add_argument("--throughput-margin-percent", type=float, default=2.0)
    args = parser.parse_args()
    if args.pairs < 2 or args.pairs % 2:
        parser.error("pairs must be an even number of at least two")
    if (
        args.comparison == "pacing"
        and args.arm == "hybrid"
        and args.spin_ns not in (5_000, 10_000, 25_000, 50_000, 100_000, 200_000)
    ):
        parser.error("hybrid pacing requires a supported --spin-ns")
    if args.comparison != "pacing" and args.spin_ns is not None:
        parser.error("--spin-ns applies only to a hybrid pacing comparison")
    if args.timer_slack_ns is not None and args.timer_slack_ns <= 0:
        parser.error("timer slack must be positive")
    if args.output.exists():
        parser.error("output directory already exists")
    try:
        selected = resolve_placement(args)
    except ValueError as error:
        parser.error(str(error))
    args.output.mkdir(parents=True)

    rng = random.Random(args.seed)
    candidate_first = [False, True] * (args.pairs // 2)
    rng.shuffle(candidate_first)
    seeds = rng.sample(range(1, 2**32), args.pairs)
    env = os.environ.copy()
    for key in (
        "SCHED_FLOW_PRODUCER_DIAG",
        "SCHED_FLOW_PRODUCER_PACING",
        "SCHED_FLOW_PRODUCER_SPIN_NS",
    ):
        env.pop(key, None)
    args.binary = args.binary.resolve()
    if args.comparison == "measurement" and not args.probe_binary:
        parser.error("measurement comparison requires --probe-binary")
    if args.probe_binary:
        args.probe_binary = args.probe_binary.resolve()

    cpu_set = [
        value
        for value in (args.cpu, args.producer_cpu, args.sibling_cpu)
        if value is not None
    ]
    context = topology_snapshot(cpu_set)
    context["recorded_at_utc"] = datetime.now(timezone.utc).isoformat()
    context["placement_policy"] = args.placement
    context["runtime_assigned_cpus"] = [args.cpu, args.producer_cpu]
    context["timer_slack_requested_ns"] = args.timer_slack_ns
    (args.output / "host-context.json").write_text(json.dumps(context, indent=2))

    attempts, pair_differences, lag_values, completion_values = [], [], [], []
    trace_count = 0
    for index, (candidate_first_run, fixture_seed) in enumerate(
        zip(candidate_first, seeds, strict=True)
    ):
        generated = _run(
            [
                sys.executable,
                "-B",
                str(DRIVER),
                "generate",
                "--workload",
                args.workload,
                "--count",
                str(args.count),
                "--spacing-ns",
                str(args.spacing_ns),
                "--window-ns",
                str(args.window_ns),
                "--seed",
                str(fixture_seed),
            ],
            env,
        )
        pair = {
            "index": index,
            "seed": fixture_seed,
            "order": [],
            "generation": generated,
            "runs": {},
            "metrics": {},
        }
        attempts.append(pair)
        if generated["returncode"] != 0:
            (args.output / f"pair-{index:03d}.json").write_text(
                json.dumps(pair, indent=2)
            )
            continue
        fixture = apply_schedule(json.loads(generated["stdout"]), args.schedule)
        fixture_path = args.output / f"fixture-{index:03d}.json"
        fixture_path.write_text(json.dumps(fixture, separators=(",", ":")))
        fixture_hash = hashlib.sha256(fixture_path.read_bytes()).hexdigest()
        probe_input = (
            f"{args.producer_cpu} {len(fixture['offers'])} "
            f"{int(fixture_hash[:16], 16)}\n"
            + "".join(
                f"{offer['id']} {offer['offer_ns']}\n" for offer in fixture["offers"]
            )
        )

        arms = comparison_arms(
            args.comparison, args.arm, args.spin_ns, args.timer_slack_ns, args.prefetch
        )
        if not candidate_first_run:
            arms.reverse()

        for label, arm, diagnostic, traced, slack_ns, prefetch in arms:
            pair["order"].append(label)
            run_env = env.copy()
            run_env["SCHED_FLOW_PRODUCER_CPU_SAMPLE"] = "1"
            if diagnostic:
                run_env["SCHED_FLOW_PRODUCER_DIAG"] = "1"
                run_env["SCHED_FLOW_PRODUCER_PACING"] = arm
                if arm == "hybrid":
                    run_env["SCHED_FLOW_PRODUCER_SPIN_NS"] = str(args.spin_ns)
            run_args = argparse.Namespace(**vars(args))
            run_args.prefetch = prefetch
            trace_path = (
                args.output / f"pair-{index:03d}-{label}.perf.data" if traced else None
            )
            if arm in ("timer-only", "descriptor-only"):
                output = _run_probe(
                    args.probe_binary, arm, probe_input, run_env, slack_ns
                )
            else:
                command = _replay_command(run_args, fixture_path, trace_path)
                output = _run(command, run_env, timer_slack_ns=slack_ns)
            pair["runs"][label] = output
            if output["returncode"] == 0:
                if arm in ("timer-only", "descriptor-only"):
                    receipt = json.loads(output["stdout"])
                    samples = [
                        event["submit_ns"] - event["planned_ns"]
                        for event in receipt["events"]
                    ]
                    pair["metrics"][label] = {
                        "producer_lag_ns": summarize_samples(samples),
                        "producer_lag_samples_ns": samples,
                        "planned_to_completion_ns": summarize_samples(samples),
                        "planned_to_completion_samples_ns": samples,
                        "producer_thread_cpu_ns": receipt["producer_thread_cpu_ns"],
                        "timer_slack_ns": slack_ns,
                        "context_switches": receipt["context_switches"],
                        "schedstat": None,
                        "submitted": len(samples),
                        "missed_offers": 0,
                        "rejected": 0,
                        "accepted": len(samples),
                        "completed": len(samples),
                        "worker_cpu_ns": 0,
                        "migrations": 0,
                        "capture_gate_pass": None,
                        "affinity_verified": receipt["affinity_verified"],
                    }
                    continue
                receipt = json.loads(output["stdout"])
                diagnostic = "\n".join(
                    line
                    for line in output["stderr"].splitlines()
                    if line.startswith("producer_diag_")
                )
                if diagnostic:
                    diagnostic += "\n"
                pair["metrics"][label] = _metric(receipt, fixture, diagnostic)
                if diagnostic:
                    _write_csv(
                        args.output / f"pair-{index:03d}-{label}.csv", diagnostic
                    )
                if traced:
                    trace_count += 1
                    analysis_path = (
                        args.output / f"pair-{index:03d}-{label}.analysis.json"
                    )
                    analyzed = _run(
                        [
                            sys.executable,
                            "-B",
                            str(ANALYZER),
                            str(args.output / f"pair-{index:03d}-{label}.csv"),
                            "--trace",
                            str(trace_path),
                        ],
                        env,
                    )
                    pair["runs"][label + "_trace_analysis"] = analyzed
                    if analyzed["returncode"] == 0:
                        analysis_path.write_text(analyzed["stdout"])
                        analysis = json.loads(analyzed["stdout"])
                        pair["metrics"][label]["trace_status"] = analysis[
                            "trace_status"
                        ]
                        pair["metrics"][label]["trace_metadata"] = analysis[
                            "trace_metadata"
                        ]
                        pair["metrics"][label]["scheduler_totals"] = analysis.get(
                            "scheduler_totals"
                        )
                    else:
                        pair["metrics"][label]["trace_status"] = "UNSUPPORTED"

        left_label, right_label = {
            "instrumentation": ("on", "off"),
            "pacing": ("candidate", "baseline"),
            "tracing": ("traced", "untraced"),
            "timer-slack": ("one-ns", "default"),
            "prefetch": ("next", "demand"),
            "measurement": ("descriptor-only", "timer-only"),
        }[args.comparison]
        if left_label in pair["metrics"] and right_label in pair["metrics"]:
            left, right = pair["metrics"][left_label], pair["metrics"][right_label]
            pair["fixture_sha256"] = hashlib.sha256(
                fixture_path.read_bytes()
            ).hexdigest()
            pair["equal_fixture_hash"] = True
            pair["equal_offered_work"] = True
            pair["equal_outcome_counts"] = {
                "submitted": left["submitted"] == right["submitted"],
                "accepted": left["accepted"] == right["accepted"],
                "rejected": left["rejected"] == right["rejected"],
                "completed": left["completed"] == right["completed"],
            }
            denominator = right["completed"]
            pair_differences.append(
                {
                    "producer_lag_p99_ns": left["producer_lag_ns"]["p99"]
                    - right["producer_lag_ns"]["p99"],
                    "producer_cpu_ns": (
                        (
                            left["producer_thread_cpu_ns"]
                            - right["producer_thread_cpu_ns"]
                        )
                        if left["producer_thread_cpu_ns"] is not None
                        and right["producer_thread_cpu_ns"] is not None
                        else None
                    ),
                    "worker_cpu_ns": left["worker_cpu_ns"] - right["worker_cpu_ns"],
                    "completion_count": left["completed"] - right["completed"],
                    "throughput_difference_percent": (
                        (100 * (left["completed"] - denominator) / denominator)
                        if denominator and args.comparison != "measurement"
                        else None
                    ),
                    "context_switches": (
                        (left["context_switches"] - right["context_switches"])
                        if left["context_switches"] is not None
                        and right["context_switches"] is not None
                        else None
                    ),
                    "migrations": left["migrations"] - right["migrations"],
                    "missed_offers": left["missed_offers"] - right["missed_offers"],
                    "rejected": left["rejected"] - right["rejected"],
                    "left_gate": left["capture_gate_pass"],
                    "right_gate": right["capture_gate_pass"],
                }
            )
            lag_values.extend(left["producer_lag_samples_ns"])
            completion_values.extend(left["planned_to_completion_samples_ns"])
        (args.output / f"pair-{index:03d}.json").write_text(json.dumps(pair, indent=2))

    context_after = topology_snapshot(cpu_set)
    context_after["recorded_at_utc"] = datetime.now(timezone.utc).isoformat()
    context_after["placement_policy"] = args.placement
    context_after["runtime_assigned_cpus"] = [args.cpu, args.producer_cpu]
    context_after["timer_slack_requested_ns"] = args.timer_slack_ns
    (args.output / "host-context-after.json").write_text(
        json.dumps(context_after, indent=2)
    )

    complete_lag = [item["producer_lag_p99_ns"] for item in pair_differences]
    complete_cpu = [
        item["producer_cpu_ns"]
        for item in pair_differences
        if item["producer_cpu_ns"] is not None
    ]
    complete_throughput = [
        item["throughput_difference_percent"]
        for item in pair_differences
        if item["throughput_difference_percent"] is not None
    ]
    left_label, right_label = {
        "instrumentation": ("on", "off"),
        "pacing": ("candidate", "baseline"),
        "tracing": ("traced", "untraced"),
        "timer-slack": ("one-ns", "default"),
        "prefetch": ("next", "demand"),
        "measurement": ("descriptor-only", "timer-only"),
    }[args.comparison]
    arm_reports = {}
    report_labels = (
        [
            label
            for label, *_ in comparison_arms(
                args.comparison,
                args.arm,
                args.spin_ns,
                args.timer_slack_ns,
                args.prefetch,
            )
        ]
        if args.comparison == "measurement"
        else [left_label, right_label]
    )
    for label in report_labels:
        arm_metrics = [
            pair["metrics"][label]
            for pair in attempts
            if label in pair.get("metrics", {})
        ]
        trace_metadata = [
            item["trace_metadata"]
            for item in arm_metrics
            if item.get("trace_metadata") is not None
        ]
        trace_expected = args.comparison == "tracing" and label == "traced"
        arm_reports[label] = {
            "runtime_outcomes": (
                "not_applicable"
                if args.comparison == "measurement"
                and label in ("timer-only", "descriptor-only")
                else "captured"
            ),
            "successful_processes": len(arm_metrics),
            "failed_processes": sum(
                pair.get("runs", {}).get(label, {}).get("returncode") != 0
                for pair in attempts
            ),
            "status": (
                "UNSUPPORTED"
                if label == "full-runtime"
                and args.comparison == "measurement"
                and not arm_metrics
                else "SUPPORTED" if arm_metrics else "NO_ATTEMPTS"
            ),
            "producer_lag_ns": summarize_samples(
                [
                    value
                    for item in arm_metrics
                    for value in item["producer_lag_samples_ns"]
                ]
            ),
            "planned_to_completion_ns": summarize_samples(
                [
                    value
                    for item in arm_metrics
                    for value in item["planned_to_completion_samples_ns"]
                ]
            ),
            "process_pairs": len(arm_metrics),
            "gate_passing_processes": sum(
                item["capture_gate_pass"] is True for item in arm_metrics
            ),
            "missed_offers": sum(item["missed_offers"] for item in arm_metrics),
            "rejected": sum(item["rejected"] for item in arm_metrics),
            "accepted": sum(item["accepted"] for item in arm_metrics),
            "completed": sum(item["completed"] for item in arm_metrics),
            "producer_thread_cpu_ns_mean": (
                statistics.mean(
                    [
                        item["producer_thread_cpu_ns"]
                        for item in arm_metrics
                        if item["producer_thread_cpu_ns"] is not None
                    ]
                )
                if any(
                    item["producer_thread_cpu_ns"] is not None for item in arm_metrics
                )
                else None
            ),
            "timer_slack_ns_observed": sorted(
                {
                    item["timer_slack_ns"]
                    for item in arm_metrics
                    if item["timer_slack_ns"] is not None
                }
            ),
            "context_switches_mean": (
                statistics.mean(
                    [
                        item["context_switches"]
                        for item in arm_metrics
                        if item["context_switches"] is not None
                    ]
                )
                if any(item["context_switches"] is not None for item in arm_metrics)
                else None
            ),
            "migrations": sum(item["migrations"] for item in arm_metrics),
            "worker_cpu_ns_mean": (
                statistics.mean([item["worker_cpu_ns"] for item in arm_metrics])
                if arm_metrics
                else None
            ),
            "trace_statuses": {
                status: sum(item.get("trace_status") == status for item in arm_metrics)
                for status in ("SUPPORTED", "INCONCLUSIVE", "UNSUPPORTED")
            },
            "trace_lost_records": (
                sum(item.get("lost_records", 0) for item in trace_metadata)
                if trace_expected and len(trace_metadata) == len(arm_metrics)
                else None
            ),
            "trace_metadata_observations": len(trace_metadata),
            "trace_cpu_coverage_complete": sum(
                item.get("cpu_coverage_complete") is True for item in trace_metadata
            ),
            "scheduler_running_ns": sum(
                (item.get("scheduler_totals") or {}).get("running_ns", 0)
                for item in arm_metrics
            ),
            "scheduler_runnable_ns": sum(
                (item.get("scheduler_totals") or {}).get("runnable_ns", 0)
                for item in arm_metrics
            ),
            "scheduler_blocked_ns": sum(
                (item.get("scheduler_totals") or {}).get("blocked_ns", 0)
                for item in arm_metrics
            ),
        }
    summary = {
        "kind": "diagnostic-only",
        "comparison": args.comparison,
        "phase": args.phase,
        "left_arm": left_label,
        "right_arm": right_label,
        "candidate_arm": args.arm if args.comparison == "pacing" else None,
        "spin_ns": args.spin_ns,
        "schedule": args.schedule,
        "workload": args.workload,
        "cache": args.cache,
        "load": args.load,
        "prefetch": args.prefetch,
        "admission": args.admission,
        "size": args.size,
        "placement": {
            "policy": args.placement,
            "cpu": args.cpu,
            "producer_cpu": args.producer_cpu,
            "sibling_cpu": args.sibling_cpu,
        },
        "timer_slack_ns": args.timer_slack_ns,
        "trace_runs": trace_count,
        "throughput_regression_margin_percent": args.throughput_margin_percent,
        "requested_pairs": args.pairs,
        "complete_pairs": len(pair_differences),
        "equal_offered_work_pairs": sum(
            bool(item.get("equal_offered_work")) for item in attempts
        ),
        "runtime_outcome_audit": runtime_outcome_audit(attempts),
        "paired_runtime_comparison_eligible": (
            None
            if args.comparison == "measurement"
            else len(pair_differences) > 0
            and all(
                all(pair.get("equal_outcome_counts", {}).values())
                for pair in attempts
                if "equal_outcome_counts" in pair
            )
        ),
        "gate_passing_pairs": sum(
            item["left_gate"] is True and item["right_gate"] is True
            for item in pair_differences
        ),
        "paired_p99_difference_mean_ns": (
            statistics.mean(complete_lag) if complete_lag else None
        ),
        "paired_p99_difference_bootstrap_95pct_ns": _paired_interval(complete_lag, rng),
        "paired_producer_cpu_difference_mean_ns": (
            statistics.mean(complete_cpu) if complete_cpu else None
        ),
        "paired_producer_cpu_difference_bootstrap_95pct_ns": _paired_interval(
            complete_cpu, rng
        ),
        "paired_throughput_difference_percent_mean": (
            statistics.mean(complete_throughput) if complete_throughput else None
        ),
        "pairs_within_throughput_regression_margin": (
            None
            if args.comparison == "measurement"
            else sum(
                value >= -args.throughput_margin_percent
                for value in complete_throughput
            )
        ),
        "arm_reports": arm_reports,
        "left_p99_offer_samples": summarize_samples(lag_values),
        "left_p99_completion_samples": summarize_samples(completion_values),
        "attempts": attempts,
    }
    (args.output / "summary.json").write_text(json.dumps(summary, indent=2))
    print(
        json.dumps({key: value for key, value in summary.items() if key != "attempts"})
    )


if __name__ == "__main__":
    main()
