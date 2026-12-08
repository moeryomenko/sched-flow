"""Discover effective benchmark capabilities from the Linux execution context."""

import argparse
from fractions import Fraction
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import stat
import subprocess


CPU_RANGE = re.compile(r"([0-9]{1,7})(?:-([0-9]{1,7}))?")
MOUNT_ESCAPE = re.compile(r"\\(040|011|012|134)")


def available(value):
    return {"status": "available", "value": value}


def unavailable(reason):
    return {"status": "unavailable", "reason": reason}


def read(root, name, parse=str):
    try:
        text = (root / name).read_text().strip()
    except PermissionError:
        return unavailable("permission-denied")
    except FileNotFoundError:
        return unavailable("not-present")
    except (OSError, UnicodeError):
        return unavailable("read-error")
    try:
        return available(parse(text))
    except ValueError:
        return unavailable("malformed")


def list_directory(path):
    try:
        return available(sorted(path.iterdir()))
    except PermissionError:
        return unavailable("permission-denied")
    except FileNotFoundError:
        return unavailable("not-present")
    except OSError:
        return unavailable("read-error")


def parse_cpu_list(text):
    if not text:
        return []
    cpus = set()
    for part in text.split(","):
        match = CPU_RANGE.fullmatch(part)
        if not match:
            raise ValueError("invalid CPU range")
        first = int(match[1])
        last = int(match[2]) if match[2] else first
        if not first <= last < 1_048_576:
            raise ValueError("invalid CPU bounds")
        cpus.update(range(first, last + 1))
    return sorted(cpus)


def mount_path(field):
    decoded = MOUNT_ESCAPE.sub(lambda match: chr(int(match[1], 8)), field)
    path = PurePosixPath(decoded)
    if path.anchor != "/" or ".." in path.parts:
        raise ValueError("unmappable mount paths")
    return path


def parse_membership(text):
    paths = [line[3:] for line in text.splitlines() if line.startswith("0::")]
    if len(paths) != 1:
        raise ValueError("missing unified membership")
    path = PurePosixPath(paths[0])
    if path.anchor != "/" or ".." in path.parts:
        raise ValueError("unmappable cgroup membership")
    return path


def parse_cpu_max(text):
    quota, period = text.split()
    period = int(period)
    quota = None if quota == "max" else int(quota)
    if period <= 0 or (quota is not None and quota <= 0):
        raise ValueError("invalid cpu.max")
    return {"quota_us": quota, "period_us": period}


def parse_memory_max(text):
    if text == "max":
        return None
    limit = int(text)
    if limit < 0:
        raise ValueError("negative memory limit")
    return limit


def cgroup_scope(root):
    membership = read(root, "proc/self/cgroup", parse_membership)
    if "value" not in membership:
        return membership
    mountinfo = read(root, "proc/self/mountinfo")
    if "value" not in mountinfo:
        return mountinfo
    member = membership["value"]
    candidates = []
    permission_denied = False
    for line in mountinfo["value"].splitlines():
        left, separator, right = line.partition(" - ")
        fields = left.split()
        if not separator or not right.startswith("cgroup2 ") or len(fields) < 6:
            continue
        try:
            mount_root, mount_point = map(mount_path, fields[3:5])
            relative = member.relative_to(mount_root)
        except ValueError:
            continue
        leaf = mount_point / relative
        try:
            if stat.S_ISDIR((root / leaf.relative_to("/")).stat().st_mode):
                candidates.append((mount_root, mount_point, leaf))
        except PermissionError:
            permission_denied = True
        except OSError:
            continue
    if not candidates:
        return unavailable(
            "permission-denied"
            if permission_denied
            else "no-visible-cgroup2-mount-for-membership"
        )
    mount_root, mount_point, leaf = min(
        candidates, key=lambda match: (len(match[0].parts), str(match[1]))
    )
    visible_limits = []
    quotas = []
    memory_limits = []
    current = leaf
    while True:
        maximum = read(root, current.relative_to("/") / "cpu.max", parse_cpu_max)
        memory = read(root, current.relative_to("/") / "memory.max", parse_memory_max)
        visible_limits.append(
            {"path": str(current), "cpu_max": maximum, "memory_max_bytes": memory}
        )
        value = maximum.get("value")
        if value and value["quota_us"] is not None:
            quotas.append(Fraction(value["quota_us"], value["period_us"]))
        if memory.get("value") is not None:
            memory_limits.append(memory["value"])
        if current == mount_point:
            break
        current = current.parent
    return available(
        {
            "membership": str(member),
            "mount_root": str(mount_root),
            "mount_point": str(mount_point),
            "mount_starts_at_visible_hierarchy_root": str(mount_root) == "/",
            "cpuset_cpus_effective": read(
                root, leaf.relative_to("/") / "cpuset.cpus.effective", parse_cpu_list
            ),
            "visible_limits": visible_limits,
            "visible_cpu_quota_cores": float(min(quotas)) if quotas else None,
            "visible_memory_limit_bytes": min(memory_limits) if memory_limits else None,
        }
    )


def discover_cpu_scope(root, affinity):
    online = read(root, "sys/devices/system/cpu/online", parse_cpu_list)
    cgroup = cgroup_scope(root)
    cpuset = cgroup.get("value", {}).get("cpuset_cpus_effective", {})
    effective = set(affinity)
    for bound in (online, cpuset):
        if "value" in bound:
            effective.intersection_update(bound["value"])
    return {
        "calling_thread_affinity": available(sorted(affinity)),
        "online_cpus": online,
        "cgroup": cgroup,
        "effective_cpus": (
            available(sorted(effective))
            if effective
            else unavailable("empty-effective-cpu-intersection")
        ),
    }


def parse_cache_size(text):
    match = re.fullmatch(r"([0-9]+)([KMG]?)", text)
    if not match:
        raise ValueError("invalid cache size")
    return int(match[1]) * 1024 ** (" KMG".index(match[2] or " "))


def effective_subset(observation, effective):
    if "value" not in observation:
        return observation
    return available(sorted(effective.intersection(observation["value"])))


def discover_topology(root, effective_cpus):
    effective = set(effective_cpus)
    records = []
    for cpu in sorted(effective):
        cpu_dir = Path(f"sys/devices/system/cpu/cpu{cpu}")
        topology = cpu_dir / "topology"
        siblings = read(root, topology / "thread_siblings_list", parse_cpu_list)
        caches = []
        directories = list_directory(root / cpu_dir / "cache")
        for directory in directories.get("value", []):
            if not re.fullmatch(r"index[0-9]+", directory.name):
                continue
            path = directory.relative_to(root)
            shared = read(root, path / "shared_cpu_list", parse_cpu_list)
            caches.append(
                {
                    "level": read(root, path / "level", int),
                    "type": read(root, path / "type"),
                    "bytes": read(root, path / "size", parse_cache_size),
                    "shared_cpus": shared,
                    "effective_shared_cpus": effective_subset(shared, effective),
                }
            )
        records.append(
            {
                "cpu": cpu,
                "package_id": read(root, topology / "physical_package_id", int),
                "core_id": read(root, topology / "core_id", int),
                "siblings": effective_subset(siblings, effective),
                "kernel_siblings": siblings,
                "caches": available(caches) if "value" in directories else directories,
                "frequency_governor": read(root, cpu_dir / "cpufreq/scaling_governor"),
                "frequency_min_khz": read(
                    root, cpu_dir / "cpufreq/scaling_min_freq", int
                ),
                "frequency_max_khz": read(
                    root, cpu_dir / "cpufreq/scaling_max_freq", int
                ),
            }
        )
    return records


def discover_pmus(root):
    devices = list_directory(root / "sys/bus/event_source/devices")
    if "value" not in devices:
        return devices
    records = []
    for path in devices["value"]:
        aliases = list_directory(path / "events")
        if "value" in aliases:
            aliases = available(
                [item.name for item in aliases["value"] if "." not in item.name]
            )
        records.append(
            {
                "name": path.name,
                "type": read(root, path.relative_to(root) / "type", int),
                "advertised_aliases": aliases,
            }
        )
    return available(records)


def processor_identity(root, cpus):
    cpuinfo = read(root, "proc/cpuinfo")
    if "value" not in cpuinfo:
        return cpuinfo
    records = {}
    for block in cpuinfo["value"].split("\n\n"):
        fields = {}
        for line in block.splitlines():
            key, separator, value = line.partition(":")
            if separator:
                fields[key.strip()] = value.strip()
        number = fields.get("processor", "")
        if number.isascii() and number.isdecimal() and len(number) < 8:
            records[int(number)] = fields
    selected = [records.get(cpu, {}) for cpu in cpus]
    models = sorted(
        {record["model name"] for record in selected if record.get("model name")}
    )
    features = [record.get("flags", record.get("Features")) for record in selected]
    return available(
        {
            "models": available(models) if models else unavailable("not-observed"),
            "kernel_reported_features": (
                available(
                    sorted(
                        set.intersection(*(set(value.split()) for value in features))
                    )
                )
                if features and all(value is not None for value in features)
                else unavailable("incomplete-processor-features")
            ),
        }
    )


def parse_meminfo(text):
    values = {}
    for line in text.splitlines():
        name, _, data = line.partition(":")
        if name in ("MemTotal", "MemAvailable"):
            amount, unit = data.split()
            if unit != "kB" or int(amount) < 0:
                raise ValueError("invalid meminfo field")
            values[name] = int(amount) * 1024
    if values.keys() != {"MemTotal", "MemAvailable"}:
        raise ValueError("missing memory fields")
    return values


def temperatures(root):
    entries = []
    devices = list_directory(root / "sys/class/hwmon")
    if "value" not in devices:
        return devices
    for device in devices["value"]:
        if not re.fullmatch(r"hwmon[0-9]+", device.name):
            continue
        sensors = list_directory(device)
        if "value" in sensors:
            sensors = available(
                [
                    {
                        "path": str(sensor.relative_to(root)),
                        "millidegrees_celsius": read(
                            root, sensor.relative_to(root), int
                        ),
                    }
                    for sensor in sensors["value"]
                    if re.fullmatch(r"temp[0-9]+_input", sensor.name)
                ]
            )
        entries.append(
            {
                "driver": read(root, device.relative_to(root) / "name"),
                "sensors": sensors,
            }
        )
    return available(entries)


def probe_io_uring(binary):
    if binary is None:
        return unavailable("native-probe-not-requested")
    try:
        result = subprocess.run(
            [binary.resolve()], capture_output=True, text=True, timeout=5, check=True
        )
        observation = json.loads(result.stdout)
    except PermissionError:
        return unavailable("permission-denied")
    except FileNotFoundError:
        return unavailable("probe-not-present")
    except (OSError, UnicodeError, ValueError, subprocess.SubprocessError):
        return unavailable("invalid-native-probe")
    if not isinstance(observation, dict):
        return unavailable("invalid-native-probe")
    if observation.get("status") == "unavailable":
        if (
            observation.get("reason")
            in ("permission-denied", "unsupported", "probe-failed")
            and observation.get("operation") in ("build", "setup", "register-probe")
            and type(observation.get("errno")) is int
        ):
            return observation
    elif observation.get("status") == "available":
        value = observation.get("value")
        if isinstance(value, dict):
            bits = value.get("feature_bits")
            last = value.get("last_opcode")
            ops = value.get("supported_opcodes")
            if (
                type(bits) is int
                and 0 <= bits <= 2**32 - 1
                and type(last) is int
                and 0 <= last <= 255
                and isinstance(ops, list)
                and all(type(op) is int and 0 <= op <= last for op in ops)
                and ops == sorted(set(ops))
            ):
                return observation
    return unavailable("invalid-native-probe")


def discover(native_probe=None):
    root = Path("/")
    scope = discover_cpu_scope(root, os.sched_getaffinity(0))
    effective = scope["effective_cpus"].get("value", [])
    devices = discover_pmus(root)
    return {
        "schema_version": 1,
        "architecture": platform.machine(),
        "kernel": platform.release(),
        "cpu_scope": scope,
        "topology": discover_topology(root, effective),
        "processor_identity": processor_identity(root, effective),
        "host_memory": read(root, "proc/meminfo", parse_meminfo),
        "thermal_sensors": temperatures(root),
        "pmu_devices": devices,
        "ibs_advertised_devices": (
            available(
                [
                    pmu["name"]
                    for pmu in devices["value"]
                    if pmu["name"].startswith("ibs_")
                ]
            )
            if "value" in devices
            else devices
        ),
        "perf_event_paranoid": read(root, "proc/sys/kernel/perf_event_paranoid", int),
        "io_uring_policy": read(root, "proc/sys/kernel/io_uring_disabled", int),
        "io_uring_probe": probe_io_uring(native_probe),
        "transparent_huge_pages": read(
            root, "sys/kernel/mm/transparent_hugepage/enabled"
        ),
        "available_clocksources": read(
            root,
            "sys/devices/system/clocksource/clocksource0/available_clocksource",
            str.split,
        ),
        "active_clocksource": read(
            root, "sys/devices/system/clocksource/clocksource0/current_clocksource"
        ),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native-probe", type=Path)
    args = parser.parse_args()
    print(json.dumps(discover(args.native_probe), indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
