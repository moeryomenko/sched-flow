"""Qualify hosted scheduler scenarios with verified affinity and cgroup scope."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import selectors
import subprocess
import sys

from saturated_smt_matrix import placements

BENCHMARKS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(BENCHMARKS), str(BENCHMARKS / "paired-score")]
from hardware import discover, parse_cpu_list
from profiling import resource_snapshot
from research import (
    bind,
    decode_json,
    file_digest,
    launch,
    measurement_lock,
    stable_environment,
    write_json,
)

CASES = (
    "idle",
    "restricted",
    "oversubscribed",
    "sibling",
    "separate",
    "quota",
    "external-contention",
    "mixed-priorities",
)
CONTENDER = """import json, os, sys
if int(sys.argv[1]):
    os.nice(int(sys.argv[1]))
print(json.dumps({"pid": os.getpid(), "cpus": sorted(os.sched_getaffinity(0)),
                  "nice": os.getpriority(os.PRIO_PROCESS, 0)}), flush=True)
while True:
    pass
"""


def settings(case, hardware, cpus):
    choices = {
        "idle": (1, 1, 200, 500),
        "restricted": (1, 2, 4000, 0),
        "oversubscribed": (4, 4, 4000, 0),
        "sibling": (2, 2, 4000, 0),
        "separate": (2, 2, 4000, 0),
        "quota": (2, 2, 8000, 0),
        "external-contention": (2, 2, 16000, 0),
        "mixed-priorities": (2, 2, 16000, 0),
    }
    submitters, workers, operations, idle = choices[case]
    primary = min(cpus)
    if case in ("sibling", "separate"):
        name = "sibling" if case == "sibling" else "separate-core"
        peer = placements(hardware, primary)[name]
        if peer is None or peer not in cpus:
            return None
        cpus = [primary, peer]
    elif case != "quota":
        cpus = [primary]
    return {
        "submitters": submitters,
        "workers": workers,
        "operations": operations,
        "idle_us": idle,
        "cpus": sorted(cpus),
    }


def verify_capture(row, config):
    if (
        row["schema_version"] != 1
        or row["benchmark"] != "hosted-scheduler-contention"
        or any(row[key] != config[key] for key in ("submitters", "workers", "idle_us"))
        or len(row["submitter_metrics"]) != config["submitters"]
        or row["completed"] != config["submitters"] * config["operations"]
        or type(row["wall_ns"]) is not int
        or row["wall_ns"] <= 0
    ):
        raise ValueError("scheduler execution did not match frozen workload")
    for submitter in row["submitter_metrics"]:
        if submitter["completed"] != config["operations"]:
            raise ValueError("scheduler submitter completion count did not match")
        for key in (
            "busy",
            "queue_full",
            "accepted_attempt_to_body_total_ns",
            "body_to_submitter_wakeup_total_ns",
            "idle_total_ns",
            "idle_overshoot_total_ns",
        ):
            if type(submitter[key]) is not int or submitter[key] < 0:
                raise ValueError("invalid scheduler receipt telemetry")
    return {
        "completed": row["completed"],
        "wall_ns": row["wall_ns"],
        "process_cpu_ns": row["process_cpu_ns"],
        "submitter_metrics": row["submitter_metrics"],
    }


def throttled(before, after):
    values = []
    for sample in (before, after):
        source = sample.get("cgroup", {}).get("cpu.stat", {})
        if source.get("status") != "available":
            return None
        fields = dict(line.split() for line in source["value"].splitlines())
        if "nr_throttled" not in fields:
            return None
        values.append(int(fields["nr_throttled"]))
    if values[1] < values[0] or values[0] < 0:
        raise ValueError("invalid cgroup CPU throttle counter")
    return values[1] - values[0]


def contender_ticks(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


@contextmanager
def competition(case, cpus, report):
    if case not in ("external-contention", "mixed-priorities"):
        yield
        return
    increment = 5 if case == "mixed-priorities" else 0
    base_priority = os.getpriority(os.PRIO_PROCESS, 0)
    if base_priority + increment > 19:
        raise ValueError("outside supported process priority range")
    argv = [sys.executable, "-B", "-c", CONTENDER, str(increment)]
    child = subprocess.Popen(argv, stdout=subprocess.PIPE)
    try:
        with selectors.DefaultSelector() as selector:
            selector.register(child.stdout, selectors.EVENT_READ)
            if not selector.select(timeout=3):
                raise ValueError("CPU competitor did not become ready")
            receipt = decode_json(child.stdout.readline())
        expected = {"pid": child.pid, "cpus": cpus, "nice": base_priority + increment}
        if receipt != expected or child.poll() is not None:
            raise ValueError("CPU competitor placement or priority did not verify")
        before = contender_ticks(child.pid)
        report["competitor"] = receipt | {
            "fixture_nice": base_priority,
            "clock_ticks_per_second": os.sysconf("SC_CLK_TCK"),
        }
        yield
        ticks = contender_ticks(child.pid) - before
        if child.poll() is not None or ticks <= 0:
            raise ValueError("CPU competitor did not run during fixture invocation")
        report["competitor"]["cpu_ticks_during_fixture"] = ticks
    finally:
        if child.poll() is None:
            child.kill()
        child.wait()
        child.stdout.close()


def run(args, report):
    binary = bind(args.binary, args.binary_sha256)
    cpu_mask = os.sched_getaffinity(0)
    cpus = parse_cpu_list(args.cpus) if args.cpus else sorted(cpu_mask)
    if not cpus or not set(cpus) <= cpu_mask:
        raise ValueError("requested CPUs are outside the effective mask")
    hardware = discover()
    config = settings(args.case, hardware, cpus)
    if config is None:
        report.update(status="UNSUPPORTED", reason="required-topology-unavailable")
        return
    before = resource_snapshot()
    if args.case == "quota":
        scope = before["cgroup_scope"].get("value")
        leaf = scope["visible_limits"][0] if scope else {}
        quota = leaf.get("cpu_max", {}).get("value")
        if (
            not scope
            or Path(leaf["path"]).name != args.expected_scope
            or not quota
            or quota["quota_us"] is None
            or quota["quota_us"] >= quota["period_us"] * config["workers"]
        ):
            raise ValueError(
                "quota requires a named cgroup with a finite leaf limit below worker demand"
            )
        if (Path(leaf["path"]) / "cgroup.procs").read_text().split() != [
            str(os.getpid())
        ]:
            raise ValueError("quota cgroup contains foreign work")
        config["cpu_max"] = quota
    write_json(args.out / "hardware.json", hardware)
    write_json(args.out / "frozen.json", config)
    report.update(
        before=before,
        frozen_sha256=file_digest(args.out / "frozen.json"),
        hardware_sha256=file_digest(args.out / "hardware.json"),
    )
    argv = [
        str(binary),
        str(config["submitters"]),
        str(config["workers"]),
        str(config["submitters"]),
        str(config["operations"]),
    ]
    if config["idle_us"]:
        argv += ["--idle-us", str(config["idle_us"])]
    stdout, stderr = (args.out / name for name in ("fixture.json", "fixture.stderr"))
    report["argv"] = argv
    try:
        os.sched_setaffinity(0, config["cpus"])
        affinity = stable_environment()
        if os.sched_getaffinity(0) != set(config["cpus"]):
            raise ValueError("effective affinity does not match frozen scenario")
        report["inherited_environment"] = affinity
        with competition(args.case, config["cpus"], report):
            code = launch(argv, stdout, stderr, 15)
        if stable_environment() != affinity:
            raise ValueError("effective host environment drifted")
    finally:
        os.sched_setaffinity(0, cpu_mask)
    report.update(
        exit_code=code, after=resource_snapshot(), fixture_sha256=file_digest(stdout)
    )
    bind(binary, args.binary_sha256)
    if code:
        raise ValueError(f"scheduler fixture exited {code}")
    report["measurement"] = verify_capture(decode_json(stdout.read_bytes()), config)
    report["cgroup_throttled_intervals"] = throttled(before, report["after"])
    if args.case == "quota" and not report["cgroup_throttled_intervals"]:
        raise ValueError("quota did not produce observed throttling")
    report["status"] = "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--case", required=True, choices=CASES)
    parser.add_argument("--cpus")
    parser.add_argument("--expected-scope")
    args = parser.parse_args()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "qualification",
        "case": args.case,
        "binary_sha256": args.binary_sha256,
        "statistical_evaluation": {"status": "NOT_RUN"},
        "causal_latency": {
            "status": "NOT_RUN",
            "reason": "requires-loss-free-scheduler-trace",
        },
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            run(args, report)
    except BlockingIOError:
        report.update(status="NOT_RUN", reason="host-lock-busy")
    except (
        OSError,
        KeyError,
        TypeError,
        ValueError,
        subprocess.SubprocessError,
    ) as error:
        report.update(status="INVALID", reason=str(error))
    finally:
        write_json(args.out / "evidence.json", report)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
