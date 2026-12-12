"""Freeze and check native BENCH inputs without executing any workload."""

import argparse
import importlib.util
import io
import json
import os
import platform
import re
import runpy
import stat
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from types import SimpleNamespace

from evaluate import read_json
from release_artifacts import (
    ADAPTERS,
    LIBRARIES,
    build_fixture,
    digest,
    encode,
    file_digest,
    git,
    require,
    validate_artifacts,
)


ROOT = Path(__file__).resolve().parent
MANIFEST = ROOT / "release-manifest.json"
METHODOLOGY = ROOT / "release-methodology.md"
LOADS = ("nominal", "near-knee", "overload")
COHORT_SEED_MIN = 100_000  # Disjoint from development and retired FILE seeds.
BINARIES = set(ADAPTERS)


def load_driver(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot import the tracked {name} generator")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CPU = load_driver("cpu_workloads", "cpu-workloads/cpu_workloads.py")
sys.path.insert(0, str(ROOT / "sample-workloads"))
SAMPLE_DESIGN = load_driver("sample_design", "sample-workloads/sample_design.py")
SAMPLES = load_driver("native_blocks", "sample-workloads/native_blocks.py")
SMT = load_driver("smt_trials", "cpu-workloads/smt_trials.py")
WHOLE_ARM = load_driver("whole_arm_descriptor", "paired-score/whole_arm_descriptor.py")


def is_digest(value):
    return isinstance(value, str) and re.fullmatch(r"[a-f0-9]{64}", value) is not None


def load_manifest():
    manifest = read_json(MANIFEST.read_bytes())
    names = {row["family"] for row in manifest["workloads"]}
    require(len(manifest["workloads"]) == len(names) == 9, "incomplete workload matrix")
    require(
        file_digest(METHODOLOGY) == manifest["methodology_sha256"],
        "frozen comparison methodology differs",
    )
    require(
        manifest["interfaces"]["whole_arm_schema"] == WHOLE_ARM.FORMAT
        and manifest["interfaces"]["sample_to_score"] == "native-blocks"
        and manifest["interfaces"]["synthetic_dispatch"] == "dispatch-fake"
        and manifest["interfaces"]["release_execution"] is None,
        "offline scorer or dispatch interface differs",
    )
    return manifest


def cases(row, llc_bytes):
    family = SAMPLE_DESIGN.designs(llc_bytes)[row["sample_family"]]
    return {
        "/".join(
            filter(None, (entry["fixture"], entry["cache"], entry["working_set"]))
        ): entry
        for entry in family.get("geometries", ())
        if entry["load"] == "nominal"
    }


def sample_case(row, case, load, llc_bytes):
    available = cases(row, llc_bytes)
    if case == "default":
        case = next(iter(available), None)
    require(case in available, f"no integrated block case for {row['family']}")
    planned = available[case]
    require(
        planned["status"] == "planned-unqualified",
        planned.get("reason", "sample unavailable"),
    )
    return (
        SAMPLES.geometry(
            planned["fixture"], load, planned["cache"], planned["working_set"]
        ),
        planned,
    )


def order(count):
    arms = ["fixed", "candidate"]
    return [arms if index % 2 == 0 else arms[::-1] for index in range(count)]


def generate(row, load, seed, case, llc_bytes):
    """Prepare a development-only first block using the accepted recipe."""
    area, planned = sample_case(row, case, load, llc_bytes)
    fixture = area["fixture"]
    adapter = runpy.run_path(str(ROOT / SAMPLES.ADAPTERS[fixture]))
    args = SimpleNamespace(
        fixture=fixture,
        load=load,
        elements=planned.get("elements"),
        deadline_ns=row["deadline_ns"],
        count=None,
        cutoff_ns=None,
        timeout_control=False,
        no_observers=False,
    )
    trace, _ = SAMPLES.prepare(args, adapter, area, seed, seed)
    return trace


def work_digest(trace):
    """Hash effective fixture inputs; metadata changes alone do not count."""
    work = dict(trace)
    for field in ("version", "repeat", "split"):
        work.pop(field, None)
    if trace.get("kind") == "tcp":
        work["seed"] %= 256
    elif trace.get("kind") == "file":
        work["seed"] %= 2**24
    elif trace.get("split") == "native-scan-dev":
        work["seed"] %= 2 ** (25 if trace["buffer_elements"] > 2**24 else 24)
    elif trace.get("split") == "native-pressure-dev":
        work.pop("seed")
    return digest(encode(work))


def matrix(manifest, split):
    quality = manifest["quality"]
    count = quality["calibration_pairs"]
    if split == "held-out":
        count = quality["held_out_pairs"] + quality["replacement_pairs"]
    for row in manifest["workloads"]:
        for case, options in cases(row, manifest["lab"]["effective_llc_bytes"]).items():
            if row["candidate"] is None or options["status"] != "planned-unqualified":
                continue
            for load in LOADS:
                for index, arms in enumerate(order(count)):
                    label = f"{row['family']}/{case}/{load}/{index + 1:02d}"
                    yield row, case, load, label, arms


def validate_cohorts(cohorts, manifest, manifest_sha):
    all_ledgers = set()
    all_work = set()
    audit_key = cohorts["calibration"]["audit_key_sha256"]
    require(is_digest(audit_key), "invalid private audit-key commitment")
    keys = {audit_key}
    for split in ("calibration", "held-out"):
        cohort = cohorts[split]
        require(
            set(cohort)
            == {"manifest_sha256", "split", "key_sha256", "audit_key_sha256", "pairs"}
            and cohort["manifest_sha256"] == manifest_sha
            and cohort["split"] == split
            and cohort["audit_key_sha256"] == audit_key
            and is_digest(cohort["key_sha256"])
            and cohort["key_sha256"] not in keys,
            "wrong manifest or reused cohort key commitment",
        )
        keys.add(cohort["key_sha256"])
        expected = {label: arms for _, _, _, label, arms in matrix(manifest, split)}
        require(cohort["pairs"].keys() == expected.keys(), f"incomplete {split} cohort")
        for label, arms in expected.items():
            record = cohort["pairs"][label]
            require(
                set(record) == {"order", "ledger_hmac_sha256", "work_hmac_sha256"}
                and record["order"] == arms,
                f"incorrect pair record or order: {label}",
            )
            for name, seen in (
                ("ledger_hmac_sha256", all_ledgers),
                ("work_hmac_sha256", all_work),
            ):
                fingerprint = record[name]
                require(
                    is_digest(fingerprint) and fingerprint not in seen,
                    f"missing or reused {name}: {label}",
                )
                seen.add(fingerprint)


def pinned_bytes(path, sha, label, maximum=8 * 1024**2):
    require(
        path is not None and is_digest(sha), f"missing externally recorded {label} pin"
    )
    require(path.is_file(), f"missing regular {label} file")
    with path.open("rb") as stream:
        payload = stream.read(maximum + 1)
    require(len(payload) <= maximum, f"oversized {label}")
    require(digest(payload) == sha, f"wrong {label} SHA-256")
    return payload


def pinned(path, sha, label):
    return read_json(pinned_bytes(path, sha, label), strict_numbers=True)


def freeze_receipt(checkout, manifest_sha, entries):
    files = {}
    for entry in entries:
        name, separator, raw_path = entry.partition("=")
        require(
            separator and name and raw_path and name not in files,
            "freeze artifacts must have distinct NAME=PATH arguments",
        )
        # Preserve adapter basenames, and bind actual resolved bytes on each check.
        path = Path(raw_path).absolute()
        require(path.is_file(), f"missing regular frozen artifact: {name}")
        files[name] = {"path": str(path), "sha256": file_digest(path)}
    return {
        "revision": git(checkout, "rev-parse", "HEAD"),
        "tree": git(checkout, "rev-parse", "HEAD^{tree}"),
        "manifest_sha256": manifest_sha,
        "files": files,
    }


def validate_freeze(freeze, checkout, manifest_sha):
    require(
        freeze["manifest_sha256"] == manifest_sha
        and freeze["revision"] == git(checkout, "rev-parse", "HEAD")
        and freeze["tree"] == git(checkout, "rev-parse", "HEAD^{tree}"),
        "freeze does not identify this checkout and manifest",
    )
    files = freeze["files"]
    required = (
        BINARIES
        | LIBRARIES.keys()
        | {
            "features.json",
            "toolchain.json",
            "build-record",
            "frozen-spec",
        }
    )
    require(
        required == files.keys(),
        "missing or unexpected fixture binary or build provenance",
    )
    paths = {}
    for name in sorted(files):
        item = files[name]
        path = Path(item["path"])
        require(
            path.is_absolute() and path.is_file() and path.name != "",
            f"missing regular frozen artifact: {name}",
        )
        require(file_digest(path) == item["sha256"], f"wrong artifact SHA-256: {name}")
        paths[name] = path
        if name in BINARIES:
            require(
                path.name == name and os.access(path, os.X_OK), f"wrong binary: {name}"
            )
    manifest = load_manifest()
    validate_artifacts(paths, checkout, manifest_sha, manifest["lab"]["liburing"])
    require(
        files["frozen-spec"]["sha256"] == manifest["spec_sha256"],
        "wrong frozen design specification",
    )
    require(
        all(file_digest(path) == files[name]["sha256"] for name, path in paths.items()),
        "pinned artifacts changed during static inspection",
    )


def validate_placement(lab):
    cpus = lab["logical_cpus"]
    topology = CPU.topology(cpus["foreground"], cpus["producer"], cpus["sibling"], True)
    require(
        cpus["producer_sibling"] in topology["producer_core"]["siblings"],
        "wrong producer physical sibling",
    )
    require(
        topology["llc"]["bytes"] == lab["effective_llc_bytes"], "wrong LLC capacity"
    )
    require(topology["llc"]["line_bytes"] == 64, "wrong named fixture cache line size")
    return cpus


def matches_lab_kernel(uname, lab):
    series = re.match(r"[0-9]+\.[0-9]+(?=[.\-+]|$)", uname.release)
    return (
        (uname.system, uname.machine) == ("Linux", "x86_64")
        and series is not None
        and series[0] == lab["kernel_series"]
    )


def validate_slot(slot, lab, manifest_sha, freeze_sha, cohort_sha):
    cpus = validate_placement(lab)
    expected_cpus = set(cpus.values())
    now = datetime.now(timezone.utc)
    require(
        slot["manifest_sha256"] == manifest_sha
        and slot["freeze_sha256"] == freeze_sha
        and slot["cohorts_sha256"] == cohort_sha,
        "quiet slot does not bind this manifest, freeze and cohort",
    )
    require(
        isinstance(slot["reservation"], str) and slot["reservation"].strip(),
        "missing quiet-slot reservation reference",
    )
    begin = datetime.fromisoformat(slot["begin_utc"])
    end = datetime.fromisoformat(slot["end_utc"])
    require(
        begin.utcoffset() == end.utcoffset() == timezone.utc.utcoffset(now)
        and begin <= now < end,
        "quiet slot is not active in UTC",
    )
    require(
        slot["hostname"] == platform.node()
        and slot["boot_id"]
        == Path("/proc/sys/kernel/random/boot_id").read_text().strip(),
        "quiet slot belongs to a different host boot",
    )
    require(
        not any(
            os.environ.get(name)
            for name in ("LD_PRELOAD", "LD_LIBRARY_PATH", "LD_AUDIT")
        ),
        "release dynamic loader overrides are present",
    )
    require(
        matches_lab_kernel(platform.uname(), lab),
        "wrong kernel series or platform",
    )
    cpu_info = Path("/proc/cpuinfo").read_text()
    require(
        lab["cpu_model"] in cpu_info and {"avx2", "clflush"} <= set(cpu_info.split()),
        "wrong CPU model or ISA",
    )
    require(
        set(slot["exclusive_cpus"]) == expected_cpus
        and os.sched_getaffinity(0) == expected_cpus,
        "quiet-slot CPU envelope differs",
    )
    cgroup = Path("/proc/self/cgroup").read_text().strip().removeprefix("0::")
    require(
        cgroup == slot["cgroup"]
        and cgroup.startswith("/")
        and cgroup != "/"
        and ".." not in Path(cgroup).parts,
        "wrong or missing delegated cgroup",
    )
    group = Path("/sys/fs/cgroup") / cgroup.lstrip("/")
    require(
        CPU.cpu_list((group / "cpuset.cpus.effective").read_text()) == expected_cpus,
        "delegated cpuset differs from reservation",
    )
    require(
        (group / "cpuset.cpus.partition").read_text().strip() == "isolated"
        and CPU.cpu_list((group / "cpuset.cpus.exclusive.effective").read_text())
        == expected_cpus,
        "quiet slot does not have a dedicated isolated CPU partition",
    )
    for name, limit in (
        ("memory.max", lab["memory_max_bytes"]),
        ("memory.swap.max", lab["memory_swap_max_bytes"]),
    ):
        require(
            (group / name).read_text().strip() == str(limit), f"{name} limit differs"
        )
    scratch = Path(slot["scratch"])
    require(
        scratch.is_absolute() and scratch.is_dir() and not scratch.is_symlink(),
        "missing private scratch directory",
    )
    usage = scratch.stat()
    space = os.statvfs(scratch)
    require(
        usage.st_uid == os.getuid()
        and stat.S_IMODE(usage.st_mode) == 0o700
        and space.f_bavail * space.f_frsize >= lab["scratch_max_bytes"]
        and slot["scratch_quota_bytes"] == lab["scratch_max_bytes"],
        "scratch owner, mode, free space or reservation quota differs",
    )
    netns = Path("/proc/self/ns/net").readlink()
    interfaces = Path("/proc/net/dev").read_text().splitlines()[2:]
    require(
        str(netns) == slot["netns"]
        and netns != Path("/proc/1/ns/net").readlink()
        and {line.split(":")[0].strip() for line in interfaces} == {"lo"},
        "TCP requires its reserved private loopback-only namespace",
    )
    require(
        Path("/sys/class/net/lo/flags").is_file()
        and int(Path("/sys/class/net/lo/flags").read_text(), 16) & 1,
        "private loopback is not up",
    )
    require(
        subprocess.check_output(
            ["pkg-config", "--modversion", "liburing"], text=True
        ).strip()
        == lab["liburing"],
        "wrong liburing tuple",
    )


def development_controls(row, fixture, cpus):
    actual = {
        "scan": (["--mode", "fixed"], ["--mode", "observe"]),
        "chase": (
            ["--mode", "fixed", "--prefetch", "demand"],
            ["--mode", "fixed", "--prefetch", "next"],
        ),
        "mixed": (
            ["--mode", "fixed", "--prefetch", "demand"],
            ["--mode", "fixed", "--prefetch", "next"],
        ),
        "file": (["--mode", "fixed"], ["--mode", "wait-for-offer"]),
        "tcp": (["--mode", "one-shot"], ["--mode", "multishot"]),
        "cancel": (["--mode", "cancel"], ["--mode", "retirement-first"]),
        "memory": (["--mode", "memory"], ["--mode", "keep-pages"]),
        "shutdown": (["--mode", "shutdown"], ["--mode", "poll-quiescence"]),
    }
    key = "chase" if fixture == "affine-chase" else fixture
    require(
        (row["fixed"], row["candidate"]) == actual[key],
        f"registered arm options differ from supported controls: {fixture}",
    )
    common = ["--cpu", str(cpus["foreground"])]
    if fixture in SAMPLES.CPU_CASES:
        common.extend(["--producer-cpu", str(cpus["producer"])])
    return {
        role: row[role] + common if row[role] is not None else None
        for role in ("fixed", "candidate")
    }


def planning_matrix(manifest):
    llc = manifest["lab"]["effective_llc_bytes"]
    designs = SAMPLE_DESIGN.designs(llc)
    declared = {row["sample_family"] for row in manifest["workloads"]}
    require(declared == designs.keys(), "manifest and accepted sample families differ")
    matrix = {}
    floor = manifest["quality"]["minimum_completed_per_p99"]
    for row in manifest["workloads"]:
        design = designs[row["sample_family"]]
        fixtures = {entry["fixture"] for entry in design.get("geometries", ())}
        expected = {row["fixture"], *row.get("additional_fixtures", ())} - {None}
        require(fixtures == expected, f"sample recipe changed for {row['family']}")
        for geometry in design.get("geometries", ()):
            for population in geometry["populations"].values():
                if population.get("status") != "inapplicable":
                    require(
                        population["expected_per_arm"] >= floor,
                        "planned population does not meet the unchanged p99 floor",
                    )
        matrix[row["family"]] = design | {
            "candidate_available": row["candidate"] is not None
            or row["family"] == "saturated-smt",
            "development_dimension": row["development_dimension"],
            "remaining": row["remaining"],
        }
    return matrix


def validate_matrix(manifest):
    matrix = planning_matrix(manifest)
    unavailable = [
        family for family, row in matrix.items() if not row["candidate_available"]
    ]
    blockers = []
    if unavailable:
        blockers.append("no integrated contrast: " + ", ".join(unavailable))
    for field, reason in (
        ("sample_to_score", "no qualified block-to-score protocol"),
        ("release_execution", "no real cohort handoff"),
    ):
        if manifest["interfaces"][field] is None:
            blockers.append(reason)
    unqualified = [
        family for family, row in matrix.items() if row["status"] != "qualified"
    ]
    if unqualified:
        blockers.append("sample allowances are unqualified: " + ", ".join(unqualified))
    require(not blockers, "release qualification remains open: " + ", ".join(blockers))


def development_smt(args, row, cpus, llc, freeze):
    require(
        args.case == "default"
        and args.load == "nominal"
        and all(
            value is None
            for value in (
                args.ledger,
                args.ledger_pin,
                args.fixed_arm,
                args.fixed_arm_pin,
                args.candidate_arm,
                args.candidate_arm_pin,
            )
        ),
        "bounded SMT trial has no load, ledger or native block options",
    )
    binary = freeze["files"][row["binary"]]
    result = {
        "contrast_status": "development-control-options",
        "development_argv": [
            "python3",
            "-B",
            str(ROOT / "cpu-workloads/smt_trials.py"),
            "run",
            binary["path"],
            "--cpu",
            str(cpus["foreground"]),
            "--sibling-cpu",
            str(cpus["sibling"]),
            "--coordinator-cpu",
            str(cpus["producer"]),
        ],
    }
    if args.smt_pair is not None or args.smt_pair_pin is not None:
        raw = pinned_bytes(
            args.smt_pair, args.smt_pair_pin, "SMT pair", SMT.MAX_RECEIPT_BYTES
        )
        pair = read_json(raw, strict_numbers=True)
        proof = SMT.audit(pair)
        for arm in pair.values():
            place = arm["topology"]
            require(
                arm["binary_sha256"] == binary["sha256"]
                and (
                    place["foreground_cpu"],
                    place["sibling_cpu"],
                    place["producer_cpu"],
                )
                == (cpus["foreground"], cpus["sibling"], cpus["producer"])
                and place["llc"]["bytes"] == llc,
                "SMT receipt differs from the checked binary or placement",
            )
        result.update(
            contrast_status=proof["status"],
            audit=proof,
            smt_pair_sha256=args.smt_pair_pin,
        )
    return result


def checked_native_pair(args, row, area, planned, ledger, cpus, llc, freeze):
    arms = {}
    controls = {
        "cpu": cpus["foreground"],
        "producer_cpu": (
            cpus["producer"] if area["fixture"] in SAMPLES.CPU_CASES else None
        ),
        "cache": area["cache"],
        "working_set": area["working_set"],
        "pause_ns": 0,
        "no_observers": False,
        "timeout_control": False,
        "deadline_ns": row["deadline_ns"],
        "target_llc_bytes": llc if area["cache"] is not None else None,
        "defer_trace_drain": False,
    }
    if area["fixture"] in SAMPLES.POLICIES:
        controls["policy_evidence_version"] = 1
    if area["fixture"] == "shutdown":
        controls["caller_affinity"] = sorted(os.sched_getaffinity(0))
    binary = freeze["files"][row["binary"]]["sha256"]
    for role, path, pin in (
        ("fixed", args.fixed_arm, args.fixed_arm_pin),
        ("candidate", args.candidate_arm, args.candidate_arm_pin),
    ):
        raw = pinned_bytes(path, pin, f"{role} arm", area["max_record_bytes"])
        replay = SAMPLES.verified_rows(
            area["fixture"],
            io.BytesIO(raw),
            area,
            ledger["seed"],
            0,
            controls["target_llc_bytes"],
        )
        receipt = next(replay, None)
        require(
            receipt is not None and next(replay, None) is None,
            f"expected one checked block in the {role} arm",
        )
        mode = row[role]
        requested = {"mode": mode[1], "prefetch": mode[3] if len(mode) == 4 else None}
        require(
            receipt["binary_sha256"] == binary
            and receipt["control"] == controls
            and receipt["requested"] == requested
            and receipt["ledger"] == ledger
            and receipt["status"] == "captured",
            f"{role} arm differs from the checked binary, workload or policy",
        )
        arms[role] = receipt
    audit = SAMPLES.match_pair(
        iter([arms["fixed"]]), iter([arms["candidate"]]), area, ledger["seed"], 0, 1
    )
    require(
        audit["contrast"] == row["development_dimension"],
        "native arm evidence does not establish the registered contrast",
    )
    description = WHOLE_ARM.describe(
        adapter="native-blocks",
        case="/".join(
            filter(None, (area["fixture"], area["cache"], area["working_set"]))
        ),
        load=args.load,
        pair=0,
        order="fixed-first",
        master=ledger["seed"],
        geometry={
            key: area[key] for key in ("fixture", "cache", "working_set", "cutoff_ns")
        }
        | {
            "elements": planned.get("elements"),
            "blocks": 1,
            "offers_per_block": len(ledger["offers"]),
            "target_llc_bytes": controls["target_llc_bytes"],
        },
        controls=controls,
        build={
            "revision": freeze["revision"],
            "tree": freeze["tree"],
            "manifest_sha256": args.freeze_pin,
        },
        arms={
            role: {
                key: receipt[key] for key in ("requested", "effective", "binary_sha256")
            }
            for role, receipt in arms.items()
        },
        ledgers=(ledger,),
    )
    return {
        "contrast_status": "development-observed",
        "audit": audit,
        "arm_descriptor": description,
        "arm_descriptor_sha256": WHOLE_ARM.commitment(description),
    }


def preflight(args, manifest, manifest_sha):
    missing = {}
    result = {
        "status": "blocked",
        "authorizes_run": False,
        "measured": False,
        "manifest_sha256": manifest_sha,
        "missing": missing,
    }
    freeze = None

    def fixture_check():
        nonlocal freeze
        receipt = pinned(args.freeze, args.freeze_pin, "freeze")
        validate_freeze(receipt, ROOT.parent, manifest_sha)
        freeze = receipt

    checks = [("fixture", fixture_check)]
    if args.development:

        def dev_pair():
            cpus = validate_placement(manifest["lab"])
            row = registered_row(manifest, args.family)
            llc = manifest["lab"]["effective_llc_bytes"]
            if row["family"] == "saturated-smt":
                require(freeze is not None, "fixture not checked")
                result.update(development_smt(args, row, cpus, llc, freeze))
                return
            require(
                args.smt_pair is None and args.smt_pair_pin is None,
                "SMT pair applies only to saturated-smt",
            )
            area, planned = sample_case(row, args.case, args.load, llc)
            result["arms"] = development_controls(row, area["fixture"], cpus)
            require(
                args.ledger is not None and args.ledger_pin is not None,
                "missing development ledger and pin",
            )
            raw = pinned_bytes(args.ledger, args.ledger_pin, "development ledger")
            ledger = read_json(raw, strict_numbers=True)
            require(
                type(ledger["seed"]) is int
                and 10_000 <= ledger["seed"] < COHORT_SEED_MIN,
                "old or invalid development cohort seed",
            )
            expected = generate(row, args.load, ledger["seed"], args.case, llc)
            require(
                raw == encode(expected),
                "development ledger differs from registered absolute schedule or work",
            )
            result["ledger_sha256"] = args.ledger_pin
            result["sample"] = area | {
                key: planned[key]
                for key in ("elements", "input_bytes")
                if key in planned
            }
            result["contrast_status"] = (
                "development-control-options" if row["candidate"] else "unavailable"
            )
            result["development_argv"] = None
            if freeze is None:
                result["development_argv_unavailable"] = "fixture not checked"
            elif planned.get("elements", 0) > 1_000_000:
                result["development_argv_unavailable"] = (
                    "above the development extent cap"
                )
            else:
                binary = freeze["files"][row["binary"]]["path"]
                options = [
                    "--master",
                    str(ledger["seed"]),
                    "--pair",
                    "0",
                    "--blocks",
                    "1",
                    "--deadline-ns",
                    str(row["deadline_ns"]),
                ]
                if area["cache"] is not None:
                    options.extend(
                        [
                            "--cache",
                            area["cache"],
                            "--working-set",
                            area["working_set"],
                            "--elements",
                            str(planned["elements"]),
                            "--llc-bytes",
                            str(llc),
                        ]
                    )
                result["development_argv"] = {
                    role: [
                        "python3",
                        "-B",
                        str(ROOT / manifest["interfaces"]["sample_blocks"]),
                        "development",
                        area["fixture"],
                        args.load,
                        binary,
                        *options,
                        "--arm",
                        role,
                        *arm,
                    ]
                    for role, arm in result["arms"].items()
                    if arm is not None
                }
            if any(
                value is not None
                for value in (
                    args.fixed_arm,
                    args.fixed_arm_pin,
                    args.candidate_arm,
                    args.candidate_arm_pin,
                )
            ):
                require(
                    result["development_argv"] is not None,
                    "native receipt requires a bounded checked fixture",
                )
                result.update(
                    checked_native_pair(
                        args, row, area, planned, ledger, cpus, llc, freeze
                    )
                )

        checks.append(("contrast", dev_pair))
    else:
        require(
            all(
                value is None
                for value in (
                    args.fixed_arm,
                    args.fixed_arm_pin,
                    args.candidate_arm,
                    args.candidate_arm_pin,
                    args.smt_pair,
                    args.smt_pair_pin,
                )
            ),
            "development receipts require --development",
        )
        checks.extend(
            (
                (
                    "contrast",
                    lambda: validate_matrix(manifest),
                ),
                (
                    "cohort",
                    lambda: validate_cohorts(
                        pinned(
                            args.cohorts, args.cohorts_pin, "paired cohort commitments"
                        ),
                        manifest,
                        manifest_sha,
                    ),
                ),
                (
                    "quiet_slot",
                    lambda: validate_slot(
                        pinned(args.slot, args.slot_pin, "quiet-slot reservation"),
                        manifest["lab"],
                        manifest_sha,
                        args.freeze_pin,
                        args.cohorts_pin,
                    ),
                ),
            )
        )
    for label, check in checks:
        try:
            check()
        except (
            AttributeError,
            ValueError,
            KeyError,
            TypeError,
            OSError,
            subprocess.SubprocessError,
        ) as error:
            missing[label] = str(error)
    if not missing and args.development:
        result["status"] = "development-inputs-checked"
    return result


def registered_row(manifest, family):
    row = next((row for row in manifest["workloads"] if row["family"] == family), None)
    require(row is not None, "choose a registered workload family")
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest="command", required=True)
    subcommands.add_parser("plan")
    build = subcommands.add_parser("build-fixture")
    build.add_argument("output", type=Path)
    build.add_argument("--parallel", type=int, default=3)
    freeze = subcommands.add_parser("freeze-receipt")
    freeze.add_argument("artifacts", nargs="+", metavar="NAME=PATH")
    development = subcommands.add_parser("development-ledger")
    development.add_argument("family")
    development.add_argument("--case", default="default")
    development.add_argument("--load", default="nominal", choices=LOADS)
    development.add_argument("--seed", type=int, default=27401)
    seal = subcommands.add_parser("commitments")
    seal.add_argument("split", choices=("calibration", "held-out"))
    seal.add_argument("--key-file", type=Path, required=True)
    seal.add_argument("--audit-key-file", type=Path, required=True)
    check = subcommands.add_parser("preflight")
    check.add_argument("--development", action="store_true")
    check.add_argument("--family")
    check.add_argument("--load", default="nominal", choices=LOADS)
    check.add_argument("--case", default="default")
    check.add_argument("--ledger", type=Path)
    check.add_argument("--ledger-pin")
    for field in ("fixed-arm", "candidate-arm", "smt-pair"):
        check.add_argument(f"--{field}", type=Path)
        check.add_argument(f"--{field}-pin")
    opening = subcommands.add_parser("open-held-out")
    opening.set_defaults(development=False)
    calibration = subcommands.add_parser("prepare-calibration")
    for command in (opening, calibration):
        command.add_argument("--key-file", type=Path, required=True)
        command.add_argument("--audit-key-file", type=Path, required=True)
        command.add_argument("--output", type=Path, required=True)
        command.set_defaults(split="held-out" if command is opening else "calibration")
    for command, names in (
        (check, ("freeze", "cohorts", "slot")),
        (opening, ("freeze", "cohorts", "slot")),
        (calibration, ("cohorts",)),
    ):
        for name in names:
            command.add_argument(f"--{name}", type=Path)
            command.add_argument(f"--{name}-pin")
    args = parser.parse_args()
    try:
        manifest = load_manifest()
        sha = file_digest(MANIFEST)
        if args.command == "plan":
            result = manifest | {"sample_matrix": planning_matrix(manifest)}
        elif args.command == "build-fixture":
            build_fixture(
                ROOT.parent,
                args.output,
                sha,
                manifest["lab"]["liburing"],
                args.parallel,
            )
            return 0
        elif args.command == "freeze-receipt":
            result = freeze_receipt(ROOT.parent, sha, args.artifacts)
            validate_freeze(result, ROOT.parent, sha)
        elif args.command == "development-ledger":
            require(
                10_000 <= args.seed < COHORT_SEED_MIN,
                "expected a development-only seed",
            )
            row = registered_row(manifest, args.family)
            payload = generate(
                row,
                args.load,
                args.seed,
                args.case,
                manifest["lab"]["effective_llc_bytes"],
            )
            print(encode(payload).decode(), end="")
            return 0
        elif args.command in ("commitments", "open-held-out", "prepare-calibration"):
            result = {
                "status": "blocked",
                "manifest_sha256": sha,
                "authorizes_run": False,
                "measured": False,
                "missing": {
                    "custody": "real cohort custody is unavailable in this offline tool"
                },
            }
        else:
            result = preflight(args, manifest, sha)
    except (
        AttributeError,
        ValueError,
        OSError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
    ) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2, allow_nan=False))
    return 2 if result.get("status") == "blocked" else 0


if __name__ == "__main__":
    raise SystemExit(main())
