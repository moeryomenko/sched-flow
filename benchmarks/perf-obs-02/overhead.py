#!/usr/bin/env python3
"""Frozen, non-release paired calibration of diagnostic observer overhead."""

import argparse
import errno
import fcntl
import hashlib
import json
import math
import os
import platform
import random
import shlex
import statistics
import struct
import subprocess
import sys
import time
from collections import defaultdict
from pathlib import Path


ROUTES = ("ts-managed", "ves-registered")
CONTRASTS = {
    "compiled-hooks": ("ordinary-primary", "hooked-primary"),
    "active-observer": ("hooked-primary", "hooked-diagnostic"),
}
WORK = {
    "count": 128,
    "elements": 1310720,
    "segment": 4096,
    "inflight": 1,
    "cache": "warm",
    "seed": 0,
}


def make_plan(seed):
    rng = random.Random(seed)
    output = []
    for cohort, size in (("exploratory", 4), ("heldout", 16)):
        block = []
        for route in ROUTES:
            for contrast in CONTRASTS:
                orders = ["AB"] * (size // 2) + ["BA"] * (size // 2)
                rng.shuffle(orders)
                for index, order in enumerate(orders):
                    block.append(
                        {
                            "cohort": cohort,
                            "route": route,
                            "contrast": contrast,
                            "index": index,
                            "order": order,
                        }
                    )
        rng.shuffle(block)
        output.extend(block)
    for index, item in enumerate(output):
        item["pair_id"] = index
    return output


def sign_interval(values, alpha):
    ordered = sorted(values)
    n = len(ordered)
    rank = 0
    tail = 1.0
    for candidate in range(1, (n + 1) // 2 + 1):
        probability = 2 * sum(math.comb(n, k) for k in range(candidate)) / (2**n)
        if probability <= alpha:
            rank, tail = candidate, probability
    if not rank:
        return None
    return {
        "lower": ordered[rank - 1],
        "upper": ordered[n - rank],
        "coverage": 1 - tail,
        "rank": rank,
        "n": n,
    }


def pair_effect(base, candidate):
    keys = (
        "completed_operations",
        "elements",
        "segment_elements",
        "requested_inflight",
        "cache_protocol",
        "checksum",
    )
    if any(item.get("status") != "ok" for item in (base, candidate)):
        return None
    if any(base.get(key) != candidate.get(key) for key in keys):
        return None
    if any(
        item.get("checksum") != expected_checksum(WORK["elements"], WORK["count"])
        for item in (base, candidate)
    ):
        return None
    if any(
        not isinstance(item.get(key), (int, float)) or item[key] <= 0
        for item in (base, candidate)
        for key in ("process_cpu_ns", "wall_ns")
    ):
        return None
    return {
        "cpu_ratio": candidate["process_cpu_ns"] / base["process_cpu_ns"],
        "throughput_ratio": base["wall_ns"] / candidate["wall_ns"],
    }


def expected_checksum(elements, turns):
    cycles, remainder = divmod(elements, 1024)
    return (
        cycles * (1024 * 1023 // 2)
        + remainder * (remainder - 1) // 2
        + elements * turns
    )


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def read_optional(path):
    try:
        return Path(path).read_text().strip()
    except OSError as error:
        return {"status": "UNSUPPORTED", "reason": str(error), "errno": error.errno}


def cgroup_namespace():
    # Linux nsfs UAPI: NS_GET_NSTYPE, NS_GET_ID and initial cgroup IDs.
    try:
        fd = os.open("/proc/self/ns/cgroup", os.O_RDONLY | os.O_CLOEXEC)
        try:
            inode = os.fstat(fd).st_ino
            namespace_type = fcntl.ioctl(fd, 0xB703)
            result = bytearray(8)
            fcntl.ioctl(fd, 0x8008B70D, result, True)
            namespace_id = struct.unpack("=Q", result)[0]
        finally:
            os.close(fd)
        initial = (
            namespace_id == 5 and namespace_type == 0x02000000 and inode == 0xEFFFFFFB
        )
        return {
            "status": "INITIAL" if initial else "NONINITIAL",
            "id": namespace_id,
            "type": namespace_type,
            "inode": inode,
        }
    except (OSError, ValueError, struct.error) as error:
        return {"status": "UNSUPPORTED", "reason": str(error)}


def directory_mount_identity(path):
    try:
        fd = os.open(path, os.O_PATH | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
        try:
            device = os.fstat(fd).st_dev
            info = Path(f"/proc/self/fdinfo/{fd}").read_text()
            ids = [
                line.split(":", 1)[1].strip()
                for line in info.splitlines()
                if line.startswith("mnt_id:")
            ]
            if len(ids) != 1:
                raise ValueError("missing or ambiguous mount ID")
            return {"mount_id": int(ids[0]), "device": device}
        finally:
            os.close(fd)
    except (OSError, ValueError) as error:
        return {"mount_id": None, "device": None, "mount_error": str(error)}


def cgroup_mount(mountinfo):
    if not isinstance(mountinfo, str):
        return {"root": None, "id": None, "nested": None}
    mounts = []
    for line in mountinfo.splitlines():
        fields = line.split()
        if len(fields) < 10 or "-" not in fields:
            return {"root": None, "id": None, "nested": None}
        # Reject escaped mount paths rather than risking an incorrect mapping.
        if "\\" in fields[3] or "\\" in fields[4]:
            return {"root": None, "id": None, "nested": None}
        separator = fields.index("-")
        if separator + 1 >= len(fields):
            return {"root": None, "id": None, "nested": None}
        mounts.append((fields[0], fields[3], fields[4], fields[separator + 1]))
    matches = [
        item for item in mounts if item[2] == "/sys/fs/cgroup" and item[3] == "cgroup2"
    ]
    nested = [item[2] for item in mounts if item[2].startswith("/sys/fs/cgroup/")]
    try:
        return (
            {"root": matches[0][1], "id": int(matches[0][0]), "nested": nested}
            if len(matches) == 1
            else {"root": None, "id": None, "nested": None}
        )
    except ValueError:
        return {"root": None, "id": None, "nested": None}


def environment(cpu):
    root = Path("/sys/devices/system/cpu")
    cpu_dir = root / f"cpu{cpu}"
    cgroup = read_optional("/proc/self/cgroup")
    ancestry = []
    if isinstance(cgroup, str):
        lines = [line[3:] for line in cgroup.splitlines() if line.startswith("0::")]
        if len(lines) == 1:
            mount = Path("/sys/fs/cgroup")
            current = mount / lines[0].lstrip("/")
            while current == mount or mount in current.parents:
                ancestry.append(
                    {
                        "path": str(current),
                        **directory_mount_identity(current),
                        **{
                            name: read_optional(current / name)
                            for name in (
                                "cpu.max",
                                "cpu.max.burst",
                                "cpu.weight",
                                "cpu.uclamp.min",
                                "cpu.uclamp.max",
                                "memory.max",
                                "memory.high",
                                "memory.swap.max",
                                "pids.max",
                                "io.max",
                                "cpuset.cpus.effective",
                                "cpuset.mems.effective",
                                "cgroup.controllers",
                                "cgroup.subtree_control",
                            )
                        },
                    }
                )
                if current == mount:
                    break
                current = current.parent
    mountinfo = read_optional("/proc/self/mountinfo")
    mount = cgroup_mount(mountinfo)
    cpuinfo = read_optional("/proc/cpuinfo")
    identity = []
    if isinstance(cpuinfo, str):
        for line in cpuinfo.splitlines():
            if line.split(":", 1)[0].strip() in (
                "vendor_id",
                "model name",
                "microcode",
            ):
                identity.append(line.strip())
    return {
        "kernel": platform.release(),
        "machine": platform.machine(),
        "cpu_identity": sorted(set(identity)),
        "caller_affinity": sorted(os.sched_getaffinity(0)),
        "online": read_optional(root / "online"),
        "governor": read_optional(cpu_dir / "cpufreq/scaling_governor"),
        "siblings": read_optional(cpu_dir / "topology/thread_siblings_list"),
        "core_id": read_optional(cpu_dir / "topology/core_id"),
        "package_id": read_optional(cpu_dir / "topology/physical_package_id"),
        "cgroup": cgroup,
        "cgroup_snapshot_scope": "listed controls and caller ancestry only; snapshots do not establish continuous stability or thread census",
        "boot_id": read_optional("/proc/sys/kernel/random/boot_id"),
        "cgroup_namespace": cgroup_namespace(),
        "cgroup_mountinfo": mountinfo,
        "cgroup_mount_root": mount["root"],
        "cgroup_mount_id": mount["id"],
        "cgroup_nested_mounts": mount["nested"],
        "cgroup_mount_path": "/sys/fs/cgroup",
        "cgroup_ancestry": ancestry,
    }


def controls_supported(host):
    required = (
        "kernel",
        "machine",
        "governor",
        "siblings",
        "core_id",
        "package_id",
        "online",
    )
    if any(not isinstance(host.get(key), str) or not host[key] for key in required):
        return False
    if not host.get("cpu_identity") or not host.get("cgroup_ancestry"):
        return False
    memberships = host.get("cgroup")
    namespace = host.get("cgroup_namespace", {})
    if (
        namespace.get("status") != "INITIAL"
        or namespace.get("id") != 5
        or namespace.get("type") != 0x02000000
        or namespace.get("inode") != 0xEFFFFFFB
        or not isinstance(host.get("boot_id"), str)
        or not host["boot_id"]
        or not isinstance(memberships, str)
        or len(memberships.splitlines()) != 1
        or not memberships.startswith("0::")
    ):
        return False
    ancestry = host["cgroup_ancestry"]
    if (
        host.get("cgroup_mount_root") != "/"
        or not ancestry
        or host.get("cgroup_nested_mounts") != []
        or not isinstance(host.get("cgroup_mount_id"), int)
    ):
        return False
    mount_path = host.get("cgroup_mount_path")
    member = memberships[3:]
    if (
        not isinstance(mount_path, str)
        or not member.startswith("/")
        or ".." in Path(member).parts
        or ancestry[-1].get("path") != mount_path
        or str(Path(mount_path) / member.lstrip("/")) != ancestry[0].get("path")
    ):
        return False
    if any(
        entry.get("mount_id") != host["cgroup_mount_id"]
        or entry.get("device") is None
        or entry.get("device") != ancestry[-1].get("device")
        for entry in ancestry
    ):
        return False
    root = ancestry[-1]
    if (
        not isinstance(root.get("cpuset.cpus.effective"), str)
        or not root["cpuset.cpus.effective"]
    ):
        return False
    for child, parent in zip(ancestry, ancestry[1:]):
        if Path(child.get("path", "")).parent != Path(parent.get("path", "")):
            return False
        enabled = parent.get("cgroup.subtree_control")
        if not isinstance(enabled, str):
            return False
        enabled = set(enabled.split())
        available = parent.get("cgroup.controllers")
        if not isinstance(available, str) or not enabled <= set(available.split()):
            return False
        for controller, key in (
            ("cpu", "cpu.max"),
            ("cpu", "cpu.max.burst"),
            ("cpu", "cpu.weight"),
            ("memory", "memory.max"),
            ("memory", "memory.high"),
            ("cpuset", "cpuset.cpus.effective"),
        ):
            value = child.get(key)
            if controller in enabled:
                if not isinstance(value, str) or not value:
                    return False
            elif not isinstance(value, dict) or value.get("errno") != errno.ENOENT:
                return False
    return True


def build_commands(directory, target):
    result = subprocess.run(
        ["ninja", "-C", str(directory), "-t", "commands", target],
        text=True,
        capture_output=True,
        check=True,
    )
    return result.stdout.splitlines()


def compile_flags(commands):
    result = {}
    for command in commands:
        tokens = shlex.split(command)
        if "-c" not in tokens:
            continue
        source = tokens[tokens.index("-c") + 1]
        if not source.endswith(".cpp"):
            continue
        flags = tuple(
            token
            for token in tokens
            if token.startswith(("-O", "-m", "-f", "-std=", "-D", "-U", "-W"))
            and not token.startswith(
                ("-DSCHED_FLOW_PERF_OBS_02", "-DPERF_OBS_02_RUNTIME_COUNTERS")
            )
        )
        result[source] = flags
    return result


def matched_flags(ordinary, instrumented):
    left, right = compile_flags(ordinary), compile_flags(instrumented)
    common = left.keys() & right.keys()
    if (
        not common
        or left.keys() - right.keys()
        or any(left[key] != right[key] for key in common)
    ):
        raise ValueError("ordinary and instrumented compiler flags do not match")
    return {key: list(left[key]) for key in sorted(common)}


def resolved_libraries(binary):
    # The fixture binary is built by this project and trusted for ldd inspection.
    from build_evidence import dynamic_libraries

    return dynamic_libraries(binary)


def source_identity(repo):
    head = subprocess.check_output(
        ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True
    ).strip()
    status = subprocess.check_output(
        [
            "git",
            "-C",
            str(repo),
            "status",
            "--porcelain=v1",
            "-z",
            "--untracked-files=all",
        ]
    )
    files = []
    for item in status.split(b"\0"):
        if not item:
            continue
        if item[:2] not in (b" M", b"??"):
            raise ValueError("unsupported staged, renamed, or deleted source state")
        name = os.fsdecode(item[3:])
        path = repo / name
        if not path.is_file():
            raise ValueError("candidate source is not a regular file")
        files.append({"path": name, "sha256": sha256(path)})
    return {"head": head, "changed_files": sorted(files, key=lambda x: x["path"])}


def load_build_record(path, expected_sha256, repo):
    from build_evidence import verify_build_record

    result = verify_build_record(path, expected_sha256, repo)
    if sha256(path) != expected_sha256:
        raise ValueError("build evidence changed during verification")
    return json.loads(Path(path).read_text()), result


def freeze(args):
    """Record an explicitly unsupported draft, never an executable cohort."""
    repo = Path(__file__).resolve().parents[2]
    out = Path(args.out).resolve()
    host = environment(args.cpu)
    if args.cpu not in host["caller_affinity"]:
        raise ValueError("selected CPU is outside the effective caller affinity")
    if not controls_supported(host):
        raise ValueError("required CPU or cgroup controls are unsupported")
    source = source_identity(repo)
    if source["head"] != "b85c813c99dbea19683d7404c73eb74452b619c3":
        raise ValueError("candidate is not based on the requested revision")
    evidence_path = str(Path(args.build_evidence).resolve())
    evidence, result = load_build_record(
        evidence_path, args.build_evidence_sha256, repo
    )
    if (
        result.get("status") != "PARTIAL_VERIFIED"
        or result.get("authorizes_run") is not False
        or result.get("release_eligible") is not False
        or evidence.get("source") != source
    ):
        raise ValueError("build evidence does not describe this candidate")
    fixtures = evidence["fixtures"]
    binaries = {name: fixtures[name + "-1"] for name in ("ordinary", "instrumented")}
    for name in binaries:
        if (
            binaries[name]["sha256"] != fixtures[name + "-2"]["sha256"]
            or sha256(binaries[name]["path"]) != binaries[name]["sha256"]
        ):
            raise ValueError("fixture binary changed during draft freeze")
    manifest = {
        "schema": "perf-obs-02-overhead-v1",
        "status": "UNSUPPORTED",
        "provenance_status": "PARTIAL_VERIFIED",
        "release_eligible": False,
        "purpose": "non-authorizing draft; no measurement, parity or release decision",
        "cpu": args.cpu,
        "host": host,
        "work": WORK,
        "source": source,
        "script_sha256": sha256(__file__),
        "build_evidence": {
            "path": evidence_path,
            "sha256": args.build_evidence_sha256,
            "verification": result,
        },
        "binaries": {
            name: {"path": item["path"], "sha256": item["sha256"]}
            for name, item in binaries.items()
        },
        "resolved_libraries": {
            name: item["dynamic_libraries"] for name, item in binaries.items()
        },
        "build_commands": evidence["build_commands"],
        "matched_complete_commands": evidence["matched_complete_commands"],
        "taskset": {"path": "/usr/bin/taskset", "sha256": sha256("/usr/bin/taskset")},
        "child_environment": {"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
        "plan_seed": args.seed,
        "plan": make_plan(args.seed),
        "pair_count_per_cohort": {"exploratory": 4, "heldout": 16},
        "multiplicity": {
            "familywise_alpha": 0.05,
            "contrasts": 4,
            "metrics_per_contrast": 2,
            "method": "Bonferroni",
        },
        "timeout_seconds_per_arm": 120,
        "limitations": [
            "not a release gate",
            "no reserved quiet core",
            "build evidence is partial",
            "single logical CPU only",
            "primary latency percentiles unsupported",
            "cgroup checks cover listed controls and caller snapshots, not all limits, threads, or continuous stability",
        ],
    }
    if (
        source_identity(repo) != source
        or environment(args.cpu) != host
        or sha256(evidence_path) != args.build_evidence_sha256
    ):
        raise ValueError("source, host, or build evidence changed during draft freeze")
    payload = (json.dumps(manifest, sort_keys=True, indent=2) + "\n").encode()
    out.mkdir(parents=True, exist_ok=False)
    path = out / "manifest.json"
    with path.open("xb") as stream:
        stream.write(payload)
        stream.flush()
        os.fsync(stream.fileno())
    print(hashlib.sha256(payload).hexdigest())


def verify_manifest(path, expected):
    if sha256(path) != expected:
        raise ValueError("manifest hash mismatch")
    manifest = json.loads(Path(path).read_text())
    if manifest.get("schema") != "perf-obs-02-overhead-v1" or manifest[
        "plan"
    ] != make_plan(manifest["plan_seed"]):
        raise ValueError("manifest plan does not match the fixed protocol")
    # No current evidence record establishes the required provenance. Ignore
    # any similarly named field supplied by a manifest until verification exists.
    manifest["_provenance_authorized"] = False
    return manifest


def arm_command(manifest, pair, arm):
    label = CONTRASTS[pair["contrast"]][0 if arm == "A" else 1]
    binary_key = "ordinary" if label == "ordinary-primary" else "instrumented"
    binary = manifest["binaries"][binary_key]["path"]
    w = manifest["work"]
    command = [
        manifest["taskset"]["path"],
        "-c",
        str(manifest["cpu"]),
        binary,
        pair["route"],
        str(w["count"]),
        str(w["elements"]),
        str(w["segment"]),
        str(w["inflight"]),
        "--cache",
        w["cache"],
    ]
    if label == "hooked-diagnostic":
        command.append("--diagnostic")
    return label, binary_key, command


def body_valid(body, pair, label, key, cpu):
    expected = {
        "arm": pair["route"],
        "status": "ok",
        "runtime_hooks_compiled": key == "instrumented",
        "release_eligible": False,
        "useful_work_check": "PASS",
        "mode": "diagnostic" if label == "hooked-diagnostic" else "primary",
        "completed_operations": WORK["count"],
        "elements": WORK["elements"],
        "segment_elements": WORK["segment"],
        "requested_inflight": 1,
        "cache_protocol": WORK["cache"],
        "checksum": expected_checksum(WORK["elements"], WORK["count"]),
        "segments_per_operation": 320,
        "effective_segment_limit": 4096,
        "combined_buffer_bytes": 10485760,
        "buffer_alignment_bytes": 64,
    }
    return (
        isinstance(body, dict)
        and all(body.get(k) == v for k, v in expected.items())
        and body.get("placement", {}).get("status") == "matched_at_snapshots"
        and body.get("placement", {}).get("expected_cpu") == cpu
    )


def journal(output, item):
    output.write(json.dumps(item, sort_keys=True, allow_nan=False) + "\n")
    output.flush()
    os.fsync(output.fileno())


def run(args):
    manifest = verify_manifest(args.manifest, args.manifest_sha256)
    if (
        manifest.get("provenance_status") != "VERIFIED"
        or manifest.get("_provenance_authorized") is not True
        or not isinstance(manifest.get("resolved_libraries"), dict)
        or set(manifest["resolved_libraries"]) != {"ordinary", "instrumented"}
    ):
        raise ValueError(
            "UNSUPPORTED: manifest lacks verified build and library provenance"
        )
    repo = Path(__file__).resolve().parents[2]
    receipt_path = Path(args.manifest).resolve().parent / "receipts.jsonl"
    plan = [(pair, arm) for pair in manifest["plan"] for arm in pair["order"]]
    with receipt_path.open("x", encoding="utf-8") as output:
        for pair, arm in plan:
            label, key, command = arm_command(manifest, pair, arm)
            item = {
                "pair_id": pair["pair_id"],
                "arm": arm,
                "label": label,
                "command": command,
                "status": "NOT_RUN",
                "reason": None,
                "returncode": None,
                "stdout": "",
                "stderr": "",
                "receipt": None,
            }
            journal(
                output,
                {
                    "pair_id": pair["pair_id"],
                    "arm": arm,
                    "event": "STARTED",
                    "label": label,
                    "command": command,
                },
            )
            try:
                before = environment(manifest["cpu"])
                item["host_before_matches"] = before == manifest["host"]
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                item.update(
                    host_before_matches=False,
                    host_before_error=f"{type(error).__name__}: {error}",
                    reason="host inspection failed",
                    event="FINISHED",
                )
                journal(output, item)
                continue
            try:
                item["binary_sha256_before"] = sha256(manifest["binaries"][key]["path"])
                expected_binary = manifest["binaries"][key]["sha256"]
                if item["binary_sha256_before"] != expected_binary:
                    raise ValueError("binary differs before library inspection")
                item["resolved_libraries_before"] = resolved_libraries(
                    manifest["binaries"][key]["path"]
                )
                item["binary_sha256_after_inspection"] = sha256(
                    manifest["binaries"][key]["path"]
                )
                valid_identity = (
                    item["resolved_libraries_before"]
                    == manifest["resolved_libraries"][key]
                    and item["binary_sha256_after_inspection"] == expected_binary
                    and sha256(manifest["taskset"]["path"])
                    == manifest["taskset"]["sha256"]
                    and sha256(__file__) == manifest["script_sha256"]
                    and source_identity(repo) == manifest["source"]
                )
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                item["identity_check_error"] = f"{type(error).__name__}: {error}"
                valid_identity = False
            if not valid_identity or not item["host_before_matches"]:
                item["reason"] = "frozen identity or host changed"
            else:
                begin = time.monotonic_ns()
                try:
                    result = subprocess.run(
                        command,
                        env=manifest["child_environment"],
                        capture_output=True,
                        text=True,
                        timeout=manifest["timeout_seconds_per_arm"],
                    )
                    item.update(
                        returncode=result.returncode,
                        stdout=result.stdout,
                        stderr=result.stderr,
                    )
                    try:
                        item["receipt"] = json.loads(result.stdout)
                    except (ValueError, TypeError):
                        pass
                    body = item["receipt"]
                    if result.returncode == 77:
                        item.update(
                            status="UNSUPPORTED", reason="fixture reported unsupported"
                        )
                    elif result.returncode != 0 or not body_valid(
                        body, pair, label, key, manifest["cpu"]
                    ):
                        item.update(
                            status="INVALID",
                            reason="fixture or receipt validation failed",
                        )
                    else:
                        item.update(status="VALID", reason=None)
                except subprocess.TimeoutExpired as error:
                    item.update(
                        status="INVALID",
                        reason="timeout",
                        stdout=str(error.stdout or ""),
                        stderr=str(error.stderr or ""),
                    )
                except OSError as error:
                    item.update(status="INVALID", reason="launch failed: " + str(error))
                item["elapsed_ns"] = time.monotonic_ns() - begin
                try:
                    item["host_after_matches"] = (
                        environment(manifest["cpu"]) == manifest["host"]
                    )
                except (OSError, ValueError, subprocess.SubprocessError) as error:
                    item["host_after_matches"] = False
                    item["host_after_error"] = f"{type(error).__name__}: {error}"
                try:
                    item["binary_sha256_before_final_inspection"] = sha256(
                        manifest["binaries"][key]["path"]
                    )
                    if (
                        item["binary_sha256_before_final_inspection"]
                        != manifest["binaries"][key]["sha256"]
                    ):
                        raise ValueError(
                            "binary differs before final library inspection"
                        )
                    item["resolved_libraries_after"] = resolved_libraries(
                        manifest["binaries"][key]["path"]
                    )
                    item["binary_sha256_after"] = sha256(
                        manifest["binaries"][key]["path"]
                    )
                    item["source_after_matches"] = (
                        source_identity(repo) == manifest["source"]
                    )
                    item["identity_after_matches"] = (
                        item["resolved_libraries_after"]
                        == manifest["resolved_libraries"][key]
                        and item["binary_sha256_after"]
                        == manifest["binaries"][key]["sha256"]
                        and sha256(__file__) == manifest["script_sha256"]
                        and sha256(manifest["taskset"]["path"])
                        == manifest["taskset"]["sha256"]
                        and item["source_after_matches"]
                    )
                except (OSError, ValueError, subprocess.SubprocessError) as error:
                    item["identity_after_error"] = f"{type(error).__name__}: {error}"
                    item["identity_after_matches"] = False
                if not item["identity_after_matches"]:
                    item.update(status="INVALID", reason="identity changed during arm")
                if not item["host_after_matches"]:
                    item.update(status="INVALID", reason="host changed during arm")
            item["event"] = "FINISHED"
            journal(output, item)
    print(str(receipt_path))


def analyze(args):
    manifest = verify_manifest(args.manifest, args.manifest_sha256)
    path = Path(args.manifest).resolve().parent / "receipts.jsonl"
    raw = path.read_text()
    lines = raw.splitlines()
    records = []
    truncated_final_line = False
    for index, line in enumerate(lines):
        if not line.strip():
            continue
        try:
            records.append(json.loads(line))
        except json.JSONDecodeError:
            if index != len(lines) - 1 or raw.endswith("\n"):
                raise ValueError("corrupt receipt journal")
            truncated_final_line = True
    libraries = manifest.get("resolved_libraries")
    qualified = (
        manifest.get("provenance_status") == "VERIFIED"
        and manifest.get("_provenance_authorized") is True
        and isinstance(libraries, dict)
        and set(libraries) == {"ordinary", "instrumented"}
    )
    indexed = defaultdict(list)
    for record in records:
        indexed[(record["pair_id"], record["arm"])].append(record)
    expected = {(pair["pair_id"], arm) for pair in manifest["plan"] for arm in "AB"}
    if set(indexed) - expected:
        raise ValueError("unexpected receipt identity")
    for items in indexed.values():
        events = [item.get("event") for item in items]
        if events not in (["STARTED"], ["STARTED", "FINISHED"]):
            raise ValueError("duplicate or out-of-order receipt events")

    def valid_attempt(pair, arm, item):
        if (
            not qualified
            or item is None
            or item.get("status") != "VALID"
            or item.get("returncode") != 0
        ):
            return False
        label, key, command = arm_command(manifest, pair, arm)
        if (
            item.get("label") != label
            or item.get("command") != command
            or not item.get("host_before_matches")
            or not item.get("host_after_matches")
            or not item.get("identity_after_matches")
            or item.get("binary_sha256_before") != manifest["binaries"][key]["sha256"]
            or item.get("binary_sha256_after_inspection")
            != manifest["binaries"][key]["sha256"]
            or item.get("binary_sha256_before_final_inspection")
            != manifest["binaries"][key]["sha256"]
            or item.get("binary_sha256_after") != manifest["binaries"][key]["sha256"]
            or item.get("resolved_libraries_before")
            != manifest["resolved_libraries"][key]
            or item.get("resolved_libraries_after")
            != manifest["resolved_libraries"][key]
        ):
            return False
        try:
            body = json.loads(item["stdout"])
        except (KeyError, ValueError, TypeError):
            return False
        return body == item.get("receipt") and body_valid(
            body, pair, label, key, manifest["cpu"]
        )

    groups = defaultdict(list)
    for pair in manifest["plan"]:
        attempts = [
            (
                items[-1]
                if len(items := indexed.get((pair["pair_id"], arm), [])) == 2
                else None
            )
            for arm in "AB"
        ]
        effect = None
        if all(valid_attempt(pair, arm, item) for arm, item in zip("AB", attempts)):
            effect = pair_effect(attempts[0]["receipt"], attempts[1]["receipt"])
        groups[(pair["cohort"], pair["route"], pair["contrast"])].append(
            (pair["pair_id"], effect)
        )
    report = {
        "schema": "perf-obs-02-overhead-report-v1",
        "release_eligible": False,
        "manifest_sha256": args.manifest_sha256,
        "receipts_sha256": sha256(path),
        "provenance_status": "VERIFIED" if qualified else "UNSUPPORTED",
        "not_run_attempts": [
            {"pair_id": pair, "arm": arm}
            for pair, arm in sorted(expected - set(indexed))
        ],
        "truncated_final_line": truncated_final_line,
        "attempt_outcomes": [],
        "interrupted_attempts": [
            {"pair_id": pair, "arm": arm}
            for (pair, arm), items in sorted(indexed.items())
            if len(items) == 1
        ],
        "timing_scope": "process CPU includes drain and shutdown; wall time ends at completion",
        "groups": [],
    }
    pair_by_id = {pair["pair_id"]: pair for pair in manifest["plan"]}
    for (pair_id, arm), items in sorted(indexed.items()):
        item = items[-1]
        stored = item.get("status", "INVALID") if len(items) == 2 else "INTERRUPTED"
        effective = stored
        reason = item.get("reason") if len(items) == 2 else "missing FINISHED event"
        if stored == "VALID" and not qualified:
            effective, reason = "UNSUPPORTED", "manifest provenance is not qualified"
        elif stored == "VALID" and not valid_attempt(pair_by_id[pair_id], arm, item):
            effective, reason = (
                "INVALID",
                "stored receipt failed independent validation",
            )
        report["attempt_outcomes"].append(
            {
                "pair_id": pair_id,
                "arm": arm,
                "stored_status": stored,
                "status": effective,
                "reason": reason,
            }
        )
    alpha = 0.05 / 8
    for (cohort, route, contrast), entries in sorted(groups.items()):
        valid = [effect for _, effect in entries if effect is not None]
        group = {
            "cohort": cohort,
            "route": route,
            "contrast": contrast,
            "planned_pairs": len(entries),
            "valid_pairs": len(valid),
            "invalid_pair_ids": [pair for pair, effect in entries if effect is None],
            "status": (
                "UNSUPPORTED"
                if not qualified
                else "COMPLETE" if len(valid) == len(entries) else "INVALID"
            ),
            "latency_comparison": "UNSUPPORTED",
            "metrics": {},
        }
        for metric in ("cpu_ratio", "throughput_ratio"):
            values = [effect[metric] for effect in valid]
            group["metrics"][metric] = {
                "paired_median": statistics.median(values) if values else None,
                "exact_sign_interval": (
                    sign_interval(values, alpha) if cohort == "heldout" else None
                ),
                "values": values,
            }
        report["groups"].append(group)
    out = path.with_name("report.json")
    with out.open("x", encoding="utf-8") as stream:
        json.dump(report, stream, sort_keys=True, indent=2, allow_nan=False)
        stream.write("\n")
    print(str(out))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    prep = sub.add_parser("freeze")
    for name in ("out", "build-evidence", "build-evidence-sha256"):
        prep.add_argument("--" + name, required=True)
    prep.add_argument("--cpu", type=int, required=True)
    prep.add_argument("--seed", type=int, default=20261208)
    for name in ("run", "analyze"):
        command = sub.add_parser(name)
        command.add_argument("--manifest", required=True)
        command.add_argument("--manifest-sha256", required=True)
    args = parser.parse_args()
    {"freeze": freeze, "run": run, "analyze": analyze}[args.action](args)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        sys.exit(1)
