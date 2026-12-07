"""Capture and audit a bounded integrated SMT development pair."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from evaluate import read_json

from cpu_workloads import Unsupported, topology


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


VERSION = 1
OFFER_COUNT = 8
AFFINE_ELEMENTS = 4096
MAX_RECEIPT_BYTES = 64 * 1024
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
WORKLOAD = "saturated-affine-avx2-temporal"
RESOURCES = (
    "runtime_threads",
    "runtime_backing_bytes",
    "runtime_control_bytes",
    "root_bytes",
)
COORDINATOR = {
    "samples": 2,
    "observed_migrations": 0,
    "affinity_verified": True,
}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def uint(value):
    require(type(value) is int and 0 <= value < 2**63, "invalid integer evidence")
    return value


def members(value, fields):
    require(
        isinstance(value, dict) and value.keys() == set(fields),
        "unexpected receipt fields",
    )


def id_list(value):
    require(
        isinstance(value, list)
        and value
        and [uint(item) for item in value] == sorted(set(value)),
        "invalid CPU set",
    )
    return set(value)


def validate_topology(place):
    members(
        place,
        (
            "online_cpus",
            "effective_cpus",
            "foreground_cpu",
            "producer_cpu",
            "sibling_cpu",
            "foreground_core",
            "producer_core",
            "sibling_core",
            "llc",
        ),
    )
    allowed = id_list(place["effective_cpus"])
    online = id_list(place["online_cpus"])
    primary, peer, producer = (
        uint(place[key]) for key in ("foreground_cpu", "sibling_cpu", "producer_cpu")
    )
    require(
        len({primary, peer, producer}) == 3
        and {primary, peer, producer} <= allowed <= online,
        "CPU roles are not distinct, allowed and online",
    )
    cores = [place[key] for key in ("foreground_core", "sibling_core", "producer_core")]
    for core in cores:
        members(core, ("siblings", "package", "core"))
        id_list(core["siblings"])
        uint(core["package"])
        uint(core["core"])
    foreground, sibling, coordinator = cores
    require(
        foreground == sibling
        and {primary, peer} <= set(foreground["siblings"])
        and producer not in foreground["siblings"]
        and producer in coordinator["siblings"]
        and not set(coordinator["siblings"]) & set(foreground["siblings"])
        and (coordinator["package"], coordinator["core"])
        != (foreground["package"], foreground["core"]),
        "topology does not establish siblings and a separate coordinator",
    )
    llc = place["llc"]
    members(llc, ("level", "bytes", "line_bytes", "shared_cpus"))
    require(
        all(uint(llc[key]) for key in ("level", "bytes", "line_bytes"))
        and {primary, peer} <= id_list(llc["shared_cpus"]),
        "invalid shared cache evidence",
    )
    return primary, peer, producer


def validate_arm(arm, permits):
    members(
        arm,
        (
            "version",
            "workload",
            "binary_sha256",
            "boot_id",
            "topology",
            "start_ns",
            "end_ns",
            "native",
        ),
    )
    require(
        uint(arm["version"]) == VERSION and arm["workload"] == WORKLOAD,
        "unexpected development workload",
    )
    require(
        isinstance(arm["binary_sha256"], str)
        and re.fullmatch(r"[a-f0-9]{64}", arm["binary_sha256"]),
        "missing native binary digest",
    )
    require(
        isinstance(arm["boot_id"], str)
        and re.fullmatch(
            r"[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}", arm["boot_id"]
        ),
        "missing host boot identity",
    )
    primary, peer, producer = validate_topology(arm["topology"])
    native = arm["native"]
    members(
        native,
        (
            *RESOURCES,
            "primary_cpu",
            "sibling_cpu",
            "permit_limit",
            "active_permits",
            "drained_permits",
            "elements",
            "sample_ns",
            "release_ns",
            "join_ns",
            "coordinator",
            "events",
        ),
    )
    require(
        (uint(native["primary_cpu"]), uint(native["sibling_cpu"])) == (primary, peer),
        "runtime sibling binding differs from topology",
    )
    require(
        uint(native["permit_limit"]) == uint(native["active_permits"]) == permits
        and uint(native["drained_permits"]) == 0,
        "requested permit policy was not saturated and drained",
    )
    limits = {name: uint(native[name]) for name in RESOURCES}
    require(
        limits["runtime_threads"] == 4
        and limits["root_bytes"] == 4096
        and all(limits.values()),
        "invalid runtime resources",
    )
    require(
        uint(native["elements"]) == AFFINE_ELEMENTS, "native workload geometry differs"
    )
    observation = native["coordinator"]
    members(observation, (*COORDINATOR, "initial_cpu", "final_cpu"))
    require(
        uint(observation["samples"]) == 2
        and uint(observation["observed_migrations"]) == 0
        and observation["affinity_verified"] is True
        and uint(observation["initial_cpu"])
        == uint(observation["final_cpu"])
        == producer,
        "coordinator placement was not verified",
    )

    start, end = uint(arm["start_ns"]), uint(arm["end_ns"])
    sample, release, joined = (
        uint(native[key]) for key in ("sample_ns", "release_ns", "join_ns")
    )
    require(start <= sample <= release < joined <= end, "invalid trial chronology")
    events = native["events"]
    require(
        isinstance(events, list) and len(events) == OFFER_COUNT,
        "incomplete offer ledger",
    )
    held = set()
    next_submit = start
    cpu_free = {primary: start, peer: start}
    work_by_cpu = {primary: [], peer: []}
    for index, event in enumerate(events):
        members(
            event,
            (
                "id",
                "cpu",
                "submit_ns",
                "decision_ns",
                "enter_ns",
                "end_ns",
                "finish_ns",
                "sum",
            ),
        )
        expected = sum(
            2 * ((index + element) % 97) + 127 for element in range(AFFINE_ELEMENTS)
        )
        require(uint(event["sum"]) == expected, "native affine output differs")
        require(uint(event["id"]) == index, "offer ledger is out of order")
        cpu = uint(event["cpu"])
        require(cpu in cpu_free, "vector work escaped expected siblings")
        submit, decision, enter, ended, finish = (
            uint(event[key])
            for key in ("submit_ns", "decision_ns", "enter_ns", "end_ns", "finish_ns")
        )
        require(
            next_submit <= submit <= decision <= sample
            and submit <= enter <= ended <= finish <= joined
            and release <= ended,
            "invalid offer, dispatch or drain chronology",
        )
        next_submit = decision
        if enter <= sample:
            require(cpu not in held, "same sibling claimed simultaneous held work")
            held.add(cpu)
        else:
            require(enter >= release, "queued work entered before permit release")
        work_by_cpu[cpu].append((enter, ended))
    for cpu, work in work_by_cpu.items():
        for enter, finish in sorted(work):
            require(cpu_free[cpu] <= enter, "one sibling ran overlapping work")
            cpu_free[cpu] = finish
    if permits == 1:
        last_finish = start
        for enter, finish in sorted(
            interval for work in work_by_cpu.values() for interval in work
        ):
            require(last_finish <= enter, "one-permit arm ran overlapping work")
            last_finish = finish
    require(
        len(held) == permits < len(events),
        "receipt does not observe simultaneous sibling saturation and queued work",
    )
    return limits


def audit(pair):
    members(pair, ("fixed", "candidate"))
    fixed, candidate = pair["fixed"], pair["candidate"]
    fixed_limits = validate_arm(fixed, 1)
    candidate_limits = validate_arm(candidate, 2)
    require(fixed_limits == candidate_limits, "unmatched runtime resources")
    for field in ("version", "workload", "binary_sha256", "boot_id", "topology"):
        require(fixed[field] == candidate[field], f"unmatched {field}")
    require(
        fixed["end_ns"] <= candidate["start_ns"],
        "trial arms overlap or run out of order",
    )
    return {
        "status": "development-observed",
        "contrast": {"core_permits": [1, 2]},
        "offers_per_arm": OFFER_COUNT,
        "workload": WORKLOAD,
        "resources": fixed_limits,
    }


def digest(path):
    with path.open("rb") as binary:
        return hashlib.file_digest(binary, "sha256").hexdigest()


def capture(binary, place, permits):
    arguments = [
        place[key] for key in ("foreground_cpu", "sibling_cpu", "producer_cpu")
    ]
    before, boot = digest(binary), BOOT_ID.read_text().strip()
    start = time.monotonic_ns()
    result = subprocess.run(
        [str(binary), *map(str, (*arguments, permits))],
        capture_output=True,
        timeout=20,
        check=False,
    )
    end = time.monotonic_ns()
    if result.returncode == 77:
        raise Unsupported(result.stderr.decode(errors="replace").strip())
    require(
        result.returncode == 0,
        f"native SMT trial failed: {result.stderr.decode(errors='replace').strip()}",
    )
    require(len(result.stdout) <= MAX_RECEIPT_BYTES, "oversized native capture")
    require(
        digest(binary) == before
        and BOOT_ID.read_text().strip() == boot
        and topology(arguments[0], arguments[2], arguments[1], True) == place,
        "binary, topology or boot changed during capture",
    )
    return {
        "version": VERSION,
        "workload": WORKLOAD,
        "binary_sha256": before,
        "boot_id": boot,
        "topology": place,
        "start_ns": start,
        "end_ns": end,
        "native": read_json(result.stdout, strict_numbers=True),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    run = commands.add_parser("run")
    run.add_argument("binary", type=Path)
    run.add_argument("--cpu", type=int, required=True)
    run.add_argument("--sibling-cpu", type=int, required=True)
    run.add_argument("--coordinator-cpu", type=int, required=True)
    inspect = commands.add_parser("audit")
    inspect.add_argument("pair", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "run":
            place = topology(args.cpu, args.coordinator_cpu, args.sibling_cpu, True)
            binary = args.binary.resolve(strict=True)
            pair = {
                arm: capture(binary, place, permits)
                for arm, permits in (("fixed", 1), ("candidate", 2))
            }
            audit(pair)
            print(encode(pair))
        else:
            with args.pair.open("rb") as receipt:
                raw = receipt.read(MAX_RECEIPT_BYTES + 1)
            require(len(raw) <= MAX_RECEIPT_BYTES, "oversized paired receipt")
            print(encode(audit(read_json(raw, strict_numbers=True))))
    except Unsupported as error:
        print(error, file=sys.stderr)
        return 77
    except (OSError, ValueError, TypeError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
