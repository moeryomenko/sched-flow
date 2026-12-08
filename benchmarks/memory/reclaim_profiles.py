"""Drive bounded anonymous-memory profiles in a dedicated local cgroup."""

import argparse
import mmap
import os
from pathlib import Path
import subprocess

from reclaim_probe import (
    bind,
    check_reclaim,
    file_digest,
    launch,
    measurement_lock,
    pressure_window,
    resource_snapshot,
    write_json,
)

MIB = 1024**2
CHUNK = MIB
PRESSURE_THRESHOLD = 32 * MIB
PROFILES = {
    "stable": (("establish", 3), ("hold", 3)),
    "increasing": (("low", 1), ("medium", 2), ("high", 3)),
    "sudden": (("step", 3),),
    "removal": (("establish", 3), ("remove", 0)),
}
ACTIVE = {"hold", "high", "step", "establish"}


def preflight(snapshot, scope):
    group = snapshot["cgroup_scope"].get("value")
    if not group:
        raise ValueError("unified cgroup scope unavailable")
    leaf = group["visible_limits"][0]
    directory = Path(leaf["path"])
    if directory.name != scope or directory == Path(group["mount_point"]):
        raise ValueError("benchmark must run in its named dedicated cgroup")
    procs = (directory / "cgroup.procs").read_text().split()
    if procs != [str(os.getpid())] or any(
        path.is_dir() for path in directory.iterdir()
    ):
        raise ValueError("benchmark cgroup contains a foreign process or child cgroup")
    expected = {
        "memory.high": PRESSURE_THRESHOLD,
        "memory.max": 96 * MIB,
        "memory.swap.max": 0,
    }
    actual = {name: (directory / name).read_text().strip() for name in expected}
    if actual != {name: str(limit) for name, limit in expected.items()}:
        raise ValueError(
            "benchmark cgroup limits must be 32 MiB high, 96 MiB max and no swap"
        )
    limit = group["visible_memory_limit_bytes"]
    if limit is None or limit < expected["memory.max"]:
        raise ValueError("a visible ancestor has insufficient memory headroom")
    current = int((directory / "memory.current").read_text())
    if not 0 < current <= 24 * MIB:
        raise ValueError("benchmark baseline exceeds its 24 MiB headroom allowance")
    return actual


def profile_targets(profile, current_bytes, headroom_mib=1):
    # Let the fixture's own faults cross memory.high. Charging a large
    # excess before it starts can spend the entire window in throttling.
    chunks = (PRESSURE_THRESHOLD - current_bytes - headroom_mib * MIB) // CHUNK
    if not 3 <= chunks <= 30:
        raise ValueError("baseline leaves insufficient headroom for a bounded stimulus")
    return [(stage, chunks * fraction // 3) for stage, fraction in PROFILES[profile]]


def resize(buffers, target_mib):
    while len(buffers) * CHUNK > target_mib * MIB:
        buffers.pop().close()
    page_size = os.sysconf("SC_PAGE_SIZE")
    while len(buffers) * CHUNK < target_mib * MIB:
        chunk = mmap.mmap(
            -1,
            CHUNK,
            flags=mmap.MAP_PRIVATE
            | mmap.MAP_ANONYMOUS
            | getattr(mmap, "MAP_POPULATE", 0),
        )
        buffers.append(chunk)
        for offset in range(0, CHUNK, page_size):
            chunk[offset] = 1


def phase(args, binary, name, target, buffers, report):
    entry = {
        "stage": name,
        "stimulus_bytes": target * MIB,
        "before": resource_snapshot(),
    }
    write_json(args.out / (name + "-before.json"), entry["before"])
    report["phases"].append(entry)
    resize(buffers, target)
    entry["after_stimulus"] = resource_snapshot()
    write_json(args.out / (name + "-stimulus.json"), entry["after_stimulus"])
    stdout = args.out / (name + ".json")
    stderr = args.out / (name + ".stderr")
    argv = [str(binary), args.policy, "concurrent", str(args.cycles)]
    code = launch(argv, stdout, stderr, 15)
    entry.update(
        after=resource_snapshot(),
        argv=argv,
        exit_code=code,
        fixture_sha256=file_digest(stdout),
    )
    if code:
        raise ValueError(f"{name} fixture exited {code}")
    entry["reclaim"] = check_reclaim(
        args.policy, stdout.read_bytes(), cycles=args.cycles, concurrent=True
    )
    entry["combined_pressure"] = pressure_window(entry["before"], entry["after"])
    entry["fixture_pressure"] = pressure_window(entry["after_stimulus"], entry["after"])
    write_json(args.out / (name + "-phase.json"), entry)


def verdict(rows):
    for row in rows:
        if row["reclaim"]["status"] != "PASS":
            return row["reclaim"]
        combined = row["combined_pressure"]
        measured = row["fixture_pressure"]
        if row["stage"] in ACTIVE:
            if combined["status"] != "PASS":
                return combined
            if measured["status"] != "PASS":
                return measured
        for observation in (combined, measured):
            if (
                observation["status"] == "UNSUPPORTED"
                or observation.get("reason") == "oom-during-pressure-window"
            ):
                return observation
        if row["stage"] in ("remove", "baseline") and any(
            observation[counter] != 0
            for observation in (combined, measured)
            for counter in ("high_events", "stall_us")
        ):
            return {
                "status": "INVALID",
                "reason": "pressure-observed-in-inactive-stage",
            }

    return {"status": "PASS"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--headroom-mib", type=int, choices=(0, 1, 2), default=1)
    parser.add_argument("--scope", required=True)
    parser.add_argument("--profile", choices=tuple(PROFILES), required=True)
    parser.add_argument("--policy", choices=("fixed", "adaptive"), required=True)
    parser.add_argument(
        "--cycles", type=int, default=8, choices=range(1, 17), metavar="1..16"
    )
    args = parser.parse_args()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "diagnostic",
        "profile": args.profile,
        "policy": args.policy,
        "binary_sha256": args.binary_sha256,
        "phases": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    buffers = []
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            binary = bind(args.binary, args.binary_sha256)
            report["limits"] = preflight(resource_snapshot(), args.scope)
            phase(args, binary, "baseline", 0, buffers, report)
            baseline = report["phases"][-1]["after"]["cgroup"]["memory.current"]
            if baseline["status"] != "available":
                raise ValueError("baseline cgroup memory counter unavailable")
            targets = profile_targets(
                args.profile, int(baseline["value"]), args.headroom_mib
            )
            report["configuration"] = {
                "baseline_current_bytes": int(baseline["value"]),
                "headroom_mib": args.headroom_mib,
                "stages": targets,
            }
            write_json(args.out / "configuration.json", report["configuration"])
            for name, target in targets:
                phase(args, binary, name, target, buffers, report)
            bind(binary, args.binary_sha256)
            report.update(verdict(report["phases"]))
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
        for chunk in buffers:
            chunk.close()
        write_json(args.out / "evidence.json", report)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
