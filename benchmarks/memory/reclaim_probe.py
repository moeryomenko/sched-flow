"""Run and qualify the bounded extent residency and cgroup pressure diagnostic."""

import argparse
from pathlib import Path
import sys
import subprocess

from pressure_test import validate

BENCHMARKS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(BENCHMARKS), str(BENCHMARKS / "paired-score")]
from profiling import resource_snapshot
from research import (
    bind,
    decode_json,
    file_digest,
    launch,
    measurement_lock,
    write_json,
)


def nonnegative(value):
    if type(value) is not int or value < 0:
        raise ValueError("invalid nonnegative count")
    return value


def check_reclaim(mode, raw, *, cycles=1, concurrent=False):
    validate(mode, raw)
    row = decode_json(raw)
    sample = row["residency"]
    tracked = nonnegative(sample["tracked_pages"])
    page_bytes = nonnegative(sample["page_bytes"])
    if tracked * page_bytes != row["live_before_purge_bytes"]:
        raise ValueError("residency geometry disagrees with released bytes")
    counts = [
        sample[name]
        for name in (
            "resident_after_touch_pages",
            "resident_before_advice_pages",
            "resident_after_advice_pages",
            "resident_after_reuse_pages",
        )
    ]
    if any(value is None for value in counts):
        return {"status": "UNSUPPORTED", "reason": "missing-residency-observation"}
    touched, before, after, reused = map(nonnegative, counts)
    if (
        not tracked
        or touched != tracked
        or reused != tracked
        or after > before
        or before > tracked
    ):
        raise ValueError("residency counts contradict touch, advice or reuse")
    if sample["same_addresses_reused"] is not True:
        raise ValueError("the reclaimed extent addresses were not reused")
    reclaimed = before - after
    if not reclaimed:
        raise ValueError("page advice produced no observed residency reduction")
    if reclaimed > row["pressure"]["advised_pages"]:
        raise ValueError("residency reduction exceeds the bounded advice")
    refill = nonnegative(sample["refill_and_touch_ns"])
    if not refill:
        raise ValueError("refill timer did not resolve")
    total = nonnegative(sample["total_reclaimed_pages"])
    if (
        nonnegative(sample["cycles"]) != cycles
        or nonnegative(sample["verified_cycles"]) != cycles
        or not reclaimed + cycles - 1 <= total <= reclaimed + (cycles - 1) * tracked
    ):
        raise ValueError("one or more repeated reclaim cycles failed")
    if concurrent:
        counters = row["concurrency"]
        for key in ("worker_allocations", "worker_retirements", "remote_frees"):
            if nonnegative(counters[key]) != cycles:
                raise ValueError(f"incomplete concurrent fixture {key}")
    elif "concurrency" in row:
        raise ValueError("unexpected concurrent workload")
    process = row["process"]
    if process["scope"] != "fixture":
        raise ValueError("process statistics belong to the wrong scope")
    observations = {}
    for metric, before_key, after_key, unit in (
        ("rss", "rss_before_bytes", "rss_after_bytes", "bytes"),
        ("pss", "pss_before_bytes", "pss_after_bytes", "bytes"),
        ("minor_faults", "minor_faults_before", "minor_faults_after", "faults"),
        ("major_faults", "major_faults_before", "major_faults_after", "faults"),
    ):
        start, stop = process[before_key], process[after_key]
        if start is None or stop is None:
            observations[metric] = {
                "status": "unavailable",
                "reason": "missing-process-sample",
            }
            continue
        change = nonnegative(stop) - nonnegative(start)
        if unit == "faults" and change < 0:
            raise ValueError("process fault counter went backwards")
        observations[metric] = {
            "status": "available",
            "unit": unit,
            "before": start,
            "after": stop,
            "delta": change,
        }
    return {
        "status": "PASS",
        "reclaimed_resident_bytes": reclaimed * page_bytes,
        "total_reclaimed_resident_bytes": total * page_bytes,
        "verified_cycles": cycles,
        **({"concurrency": counters} if concurrent else {}),
        "process": observations,
        "reused_resident_bytes": reused * page_bytes,
        "refill_and_touch_ns": refill,
    }


def counter(snapshot, filename, field, prefix=None):
    item = snapshot.get("cgroup", {}).get(filename, {})
    if item.get("status") != "available":
        return None
    if prefix is None:
        values = [
            value
            for key, value in (line.split() for line in item["value"].splitlines())
            if key == field
        ]
    else:
        values = [
            token.split("=", 1)[1]
            for line in item["value"].splitlines()
            if line.startswith(prefix + " ")
            for token in line.split()[1:]
            if token.startswith(field + "=")
        ]
    if len(values) != 1 or not values[0].isascii() or not values[0].isdecimal():
        raise ValueError(f"invalid {filename} counter {field}")
    return int(values[0])


def pressure_window(before, after):
    """Require both local reclaim throttling and time stalled in this leaf."""
    groups = [snap["cgroup_scope"].get("value") for snap in (before, after)]
    if not all(groups):
        return {"status": "UNSUPPORTED", "reason": "cgroup-v2-scope-unavailable"}
    paths = [group["visible_limits"][0]["path"] for group in groups]
    if paths[0] != paths[1] or before["monotonic_ns"] >= after["monotonic_ns"]:
        raise ValueError("memory pressure observation scope changed")
    deltas = {}
    for output, file, field, prefix in (
        ("high_events", "memory.events.local", "high", None),
        ("stall_us", "memory.pressure", "total", "some"),
        ("oom", "memory.events.local", "oom", None),
        ("oom_kill", "memory.events.local", "oom_kill", None),
    ):
        start, stop = (counter(s, file, field, prefix) for s in (before, after))
        if start is None or stop is None:
            return {"status": "UNSUPPORTED", "reason": f"missing-{file}"}
        if stop < start:
            raise ValueError(f"non-monotonic cgroup counter {field}")
        deltas[output] = stop - start
    if deltas["oom"] or deltas["oom_kill"]:
        return {"status": "INVALID", "reason": "oom-during-pressure-window", **deltas}
    if not deltas["high_events"] or not deltas["stall_us"]:
        return {"status": "INVALID", "reason": "pressure-not-established", **deltas}
    return {"status": "PASS", **deltas}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--concurrent", action="store_true")
    parser.add_argument("--cycles", type=int, default=1)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--policy", choices=("fixed", "adaptive"), required=True)
    parser.add_argument("--require-pressure", action="store_true")
    args = parser.parse_args()
    if not 1 <= args.cycles <= 64:
        parser.error("--cycles must be between 1 and 64")
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "diagnostic",
        "pressure_required": args.require_pressure,
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            binary = bind(args.binary, args.binary_sha256)
            stdout, stderr = (
                args.out / name for name in ("fixture.json", "fixture.stderr")
            )
            workload = "concurrent" if args.concurrent else "residency"
            argv = [str(binary), args.policy, workload, str(args.cycles)]
            report.update(
                argv=argv, binary_sha256=args.binary_sha256, before=resource_snapshot()
            )
            code = launch(argv, stdout, stderr, 10)
            report.update(
                after=resource_snapshot(),
                exit_code=code,
                fixture_sha256=file_digest(stdout),
            )
            bind(binary, args.binary_sha256)
            if code:
                raise ValueError(f"residency fixture exited {code}")
            reclaim = check_reclaim(
                args.policy,
                stdout.read_bytes(),
                cycles=args.cycles,
                concurrent=args.concurrent,
            )
            pressure = pressure_window(report["before"], report["after"])
            report.update(reclaim=reclaim, cgroup_pressure=pressure)
            report["status"] = (
                pressure["status"]
                if args.require_pressure and reclaim["status"] == "PASS"
                else reclaim["status"]
            )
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
