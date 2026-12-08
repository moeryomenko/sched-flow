"""Shared benchmark counter evidence conventions."""

import errno
from decimal import Decimal, InvalidOperation
import json
from pathlib import Path
import re
import shutil
import subprocess
import time

from hardware import cgroup_scope, read

UINT64_MAX = (1 << 64) - 1
OPEN_REASONS = {
    errno.EACCES: "permission-denied",
    errno.EPERM: "permission-denied",
    errno.ENOSYS: "unsupported",
    errno.EOPNOTSUPP: "unsupported",
}


def counter_read(event, unit, reading=None, *, open_error=None, useful_work=None):
    """Describe one perf read; useful work must match the capture's scope."""
    result = {"event": event, "unit": unit}
    if open_error is not None:
        return result | {
            "status": "unavailable",
            "reason": OPEN_REASONS.get(open_error, "open-failed"),
            "errno": open_error,
        }
    if reading is None:
        return result | {"status": "unavailable", "reason": "missing-counter-read"}
    if (
        not isinstance(reading, (tuple, list))
        or len(reading) != 3
        or any(
            type(value) is not int or not 0 <= value <= UINT64_MAX for value in reading
        )
        or reading[2] > reading[1]
    ):
        return result | {"status": "invalid", "reason": "malformed-counter-read"}
    raw, enabled, running = reading
    result |= {
        "raw": raw,
        "time_enabled_ns": enabled,
        "time_running_ns": running,
    }
    if not running:
        return result | {"status": "unavailable", "reason": "counter-did-not-run"}
    scaled = raw * enabled / running if running != enabled else raw
    result |= {
        "status": "available",
        "scaled": scaled,
        "scaling_ratio": [enabled, running],
        "multiplexed": enabled != running,
    }
    if type(useful_work) is int and useful_work > 0:
        result["useful_operations"] = useful_work
        result["per_useful_operation"] = scaled / useful_work
    else:
        result["normalization"] = {
            "status": "unavailable",
            "reason": "positive-matching-useful-work-required",
        }
    return result


def native_command(binary, output, argv):
    return [str(binary.resolve()), "--output", str(output.resolve()), "--", *argv]


def stat_command(output, events, argv, *, raw=False):
    return [
        shutil.which("perf") or "perf",
        "stat",
        *(("--no-scale",) if raw else ()),
        "-x",
        ";",
        "-o",
        str(output.resolve()),
        "-e",
        ",".join(events),
        "--",
        *argv,
    ]


def read_stat_capture(path):
    """Decode raw perf stat output without claiming exact enabled time."""
    try:
        lines = path.read_text().splitlines()
    except (OSError, UnicodeError):
        return {
            "schema_version": 1,
            "status": "unavailable",
            "reason": "missing-stat-output",
        }
    counters = []
    for line in lines:
        if not line or line.lstrip().startswith("#"):
            continue
        fields = line.split(";")
        if len(fields) < 5:
            return {
                "schema_version": 1,
                "status": "invalid",
                "reason": "malformed-stat-output",
            }
        raw, unit, event, running, percent = fields[:5]
        counter = {"event": event, "unit": unit or "count"}
        if raw in ("<not counted>", "<not supported>"):
            counter |= {"status": "unavailable", "reason": raw[1:-1].replace(" ", "-")}
        else:
            try:
                if not all(
                    re.fullmatch(r"[0-9]{1,30}(?:\.[0-9]{1,9})?", field)
                    for field in (raw, percent)
                ):
                    raise ValueError
                value = Decimal(raw)
                share = Decimal(percent)
                running_ns = int(running)
                if (
                    not value.is_finite()
                    or not share.is_finite()
                    or value < 0
                    or not 0 <= share <= 100
                    or running_ns < 0
                ):
                    raise ValueError
            except (InvalidOperation, ValueError):
                return {
                    "schema_version": 1,
                    "status": "invalid",
                    "reason": "malformed-stat-counter",
                }
            counter |= {
                "raw_decimal": str(value),
                "running_ns": running_ns,
                "reported_running_percent": str(share),
            }
            if share and running_ns:
                counter |= {
                    "status": "available",
                    "scaled_estimate_decimal": str(value * 100 / share),
                }
            else:
                counter |= {"status": "unavailable", "reason": "counter-did-not-run"}
        counters.append(counter)
    if not any(counter["status"] == "available" for counter in counters):
        return {
            "schema_version": 1,
            "status": "unavailable",
            "reason": "no-observed-counters",
            "counters": counters,
        }
    return {
        "schema_version": 1,
        "status": "available",
        "scope": "command",
        "counters": counters,
    }


def record_command(output, events, argv, *, cpus=()):
    command = [shutil.which("perf") or "perf", "record", "-o", str(output.resolve())]
    if cpus:
        command.extend(("-a", "-C", ",".join(map(str, cpus))))
    for event in events:
        command.extend(("-e", event))
    return [*command, "--", *argv]


def recorded_events(path):
    try:
        result = subprocess.run(
            [shutil.which("perf") or "perf", "evlist", "-i", str(path.resolve())],
            capture_output=True,
            text=True,
            timeout=10,
            check=True,
        )
    except (OSError, UnicodeError, subprocess.SubprocessError):
        return None
    return {line.strip() for line in result.stdout.splitlines() if line.strip()}


def recording_failure(diagnostics):
    lowered = diagnostics.lower()
    if any(
        message in lowered
        for message in (
            "permission denied",
            "operation not permitted",
            "no permissions",
            "access to performance monitoring and observability operations is limited",
        )
    ):
        return "permission-denied"
    if "in per-thread mode" in lowered:
        return "unsupported-event-scope"
    if "sys_perf_event_open()" in lowered and "invalid argument" in lowered:
        return "event-open-invalid-argument"
    return "recording-failed"


def record_event_results(requested, observed, diagnostics):
    results = []
    for event in requested:
        variants = {event, event + ("u" if event.endswith("/") else ":u")}
        if observed is not None and variants & observed:
            results.append({"event": event, "status": "available"})
            continue
        related = "\n".join(
            line
            for line in diagnostics.splitlines()
            if any(name in line for name in variants)
        )
        reason = recording_failure(related)
        if reason == "recording-failed":
            reason = (
                "event-not-retained"
                if observed is not None
                else recording_failure(diagnostics)
            )
        results.append({"event": event, "status": "unavailable", "reason": reason})
    return results


def resource_snapshot(root=Path("/")):
    """Keep global PSI and visible cgroup counters in distinct scopes."""
    snapshot = {
        "monotonic_ns": time.monotonic_ns(),
        "system_pressure": {
            resource: read(root, f"proc/pressure/{resource}")
            for resource in ("cpu", "memory", "io")
        },
        "cgroup_scope": cgroup_scope(root),
    }
    group = snapshot["cgroup_scope"].get("value")
    if group:
        leaf = Path(group["visible_limits"][0]["path"]).relative_to("/")
        snapshot["cgroup"] = {
            field: read(root, leaf / field)
            for field in (
                "cpu.stat",
                "cpu.pressure",
                "memory.current",
                "memory.peak",
                "memory.stat",
                "memory.events",
                "memory.events.local",
                "memory.pressure",
                "memory.swap.current",
                "io.stat",
                "io.pressure",
            )
        }
    return snapshot


def read_native_capture(path, *, useful_work=None):
    try:
        raw = json.loads(path.read_text())
    except (OSError, UnicodeError, ValueError):
        return {
            "schema_version": 1,
            "status": "invalid",
            "reason": "missing-or-invalid-native-report",
        }
    return parse_native_capture(raw, useful_work=useful_work)


def parse_native_capture(raw, *, scope="command-and-inherited-tasks", useful_work=None):
    if (
        not isinstance(raw, dict)
        or type(raw.get("schema_version")) is not int
        or raw["schema_version"] != 1
        or raw.get("scope") != scope
        or type(raw.get("wall_ns")) is not int
        or raw["wall_ns"] < 0
        or type(raw.get("workload_exit")) is not int
        or not isinstance(raw.get("counters"), list)
    ):
        return {
            "schema_version": 1,
            "status": "invalid",
            "reason": "invalid-native-report-schema",
        }
    counters = []
    seen = set()
    for event in raw["counters"]:
        if (
            not isinstance(event, dict)
            or not isinstance(event.get("event"), str)
            or event["event"] in seen
            or event.get("unit") not in ("count", "ns")
        ):
            return {
                "schema_version": 1,
                "status": "invalid",
                "reason": "invalid-native-counter-schema",
            }
        name, unit = event["event"], event["unit"]
        seen.add(name)
        if type(event.get("read_errno")) is int:
            counters.append(
                {
                    "event": name,
                    "unit": unit,
                    "status": "unavailable",
                    "reason": "read-failed",
                    "errno": event["read_errno"],
                }
            )
        else:
            reading = event.get("reading")
            failure = event.get("open_errno")
            if not isinstance(reading, list) and type(failure) is not int:
                counters.append(
                    {
                        "event": name,
                        "unit": unit,
                        "status": "invalid",
                        "reason": "invalid-native-counter-schema",
                    }
                )
                continue
            counters.append(
                counter_read(
                    name, unit, reading, open_error=failure, useful_work=useful_work
                )
            )
    if raw["workload_exit"] != 0:
        status = {"status": "invalid", "reason": "workload-failed"}
    elif any(counter["status"] == "invalid" for counter in counters):
        status = {"status": "invalid", "reason": "invalid-counter-data"}
    elif any(counter["status"] == "available" for counter in counters):
        status = {"status": "available"}
    else:
        status = {"status": "unavailable", "reason": "no-observed-counters"}
    return raw | status | {"counters": counters}
