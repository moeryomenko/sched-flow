#!/usr/bin/env python3
"""Produce non-release evidence from two clean builds of each diagnostic variant."""

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path
from collections import Counter

import overhead

ENV = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}
TOOLS = (
    "cmake",
    "ninja",
    "clang++",
    "pkg-config",
    "ldd",
    "readelf",
    "llvm-ar",
    "llvm-ranlib",
    "strace",
)


def executable_identity(name):
    found = shutil.which(name, path=ENV["PATH"])
    if found is None:
        raise ValueError(f"missing tool: {name}")
    resolved = str(Path(found).resolve(strict=True))
    version = subprocess.check_output(
        [found, "--version"], env=ENV, text=True, stderr=subprocess.STDOUT
    )
    return {
        "invoked": found,
        "resolved": resolved,
        "sha256": overhead.sha256(resolved),
        "version": version,
    }


def verify_tool_files(recorded):
    if set(recorded) != set(TOOLS):
        raise ValueError("build tool list differs")
    for name in TOOLS:
        found = shutil.which(name, path=ENV["PATH"])
        if found is None:
            raise ValueError("build tool unavailable")
        resolved = str(Path(found).resolve(strict=True))
        expected = recorded[name]
        if (
            found != expected["invoked"]
            or resolved != expected["resolved"]
            or overhead.sha256(resolved) != expected["sha256"]
        ):
            raise ValueError("build tool file identity changed")


def dynamic_libraries(binary):
    result = subprocess.run(
        ["/usr/bin/ldd", str(binary)],
        env=ENV,
        capture_output=True,
        text=True,
        check=True,
        timeout=5,
    )
    libraries = []
    for line in result.stdout.splitlines():
        line = line.strip()
        if line.startswith("linux-vdso"):
            libraries.append({"name": "linux-vdso", "status": "KERNEL_PROVIDED"})
            continue
        match = re.fullmatch(r"(\S+) => (\S+) \(0x[0-9a-fA-F]+\)", line)
        if match:
            name, path = match.groups()
        else:
            match = re.fullmatch(r"(/\S+) \(0x[0-9a-fA-F]+\)", line)
            if not match:
                raise ValueError(
                    f"unresolved or unrecognized dynamic dependency: {line}"
                )
            path = name = match.group(1)
        if not path.startswith("/"):
            raise ValueError(f"dynamic dependency is not absolute: {line}")
        resolved = str(Path(path).resolve(strict=True))
        libraries.append(
            {
                "name": name,
                "path": path,
                "resolved": resolved,
                "sha256": overhead.sha256(resolved),
            }
        )
    if not libraries:
        raise ValueError("dynamic dependency list is empty")
    return libraries


def executed_programs(trace):
    result = []
    quoted = r'("(?:[^"\\]|\\.)*")'
    patterns = {
        "execve": re.compile(r"execve\(\s*" + quoted),
        "execveat": re.compile(r"execveat\(\s*[^,]+,\s*" + quoted),
    }
    for line in trace.read_text().splitlines():
        if (
            "execve(" not in line
            and "execveat(" not in line
            and "execve resumed>" not in line
            and "execveat resumed>" not in line
        ):
            continue
        if "<unfinished ...>" in line or "resumed>" in line:
            result.append(
                {
                    "status": "UNSUPPORTED",
                    "reason": "unfinished or resumed call",
                    "trace_line": line,
                }
            )
            continue
        if not re.search(r"= 0\s*$", line):
            if not re.search(r"= -1 E[A-Z0-9_]+(?:\s|$)", line):
                result.append(
                    {
                        "status": "UNSUPPORTED",
                        "reason": "unknown syscall result",
                        "trace_line": line,
                    }
                )
            continue
        syscall = "execveat" if "execveat(" in line else "execve"
        match = patterns[syscall].search(line)
        if not match:
            result.append(
                {
                    "status": "UNSUPPORTED",
                    "reason": "unparsed exec call",
                    "trace_line": line,
                }
            )
            continue
        try:
            name = json.loads(match.group(1))
        except ValueError:
            result.append(
                {
                    "status": "UNSUPPORTED",
                    "reason": "unparsed exec path",
                    "trace_line": line,
                }
            )
            continue
        path = Path(name)
        if not name or not path.is_absolute():
            result.append(
                {
                    "syscall": syscall,
                    "path": name,
                    "status": "UNSUPPORTED",
                    "reason": "relative or descriptor-based executable",
                }
            )
            continue
        try:
            resolved = str(path.resolve(strict=True))
            digest = overhead.sha256(resolved)
        except OSError as error:
            result.append(
                {
                    "syscall": syscall,
                    "path": name,
                    "status": "UNSUPPORTED",
                    "reason": str(error),
                }
            )
            continue
        result.append(
            {
                "syscall": syscall,
                "path": name,
                "resolved": resolved,
                "sha256_after": digest,
                "status": "POST_EXECUTION_HASH",
            }
        )
    return result


def run_command(command, directory, source, repo, journal, trace_exec=False):
    if overhead.source_identity(repo) != source:
        raise ValueError("candidate changed before build command")
    number = len(list(directory.glob("*.log")))
    log_path = directory / f"{number:02d}.log"
    trace_path = directory / f"{number:02d}-exec.trace"
    executed = (
        [
            "/usr/bin/strace",
            "-ff",
            "-qq",
            "-e",
            "trace=execve,execveat",
            "-s",
            "4096",
            "-o",
            str(trace_path),
            "--",
            *command,
        ]
        if trace_exec
        else command
    )
    record = {
        "command": command,
        "executed_command": executed,
        "cwd": str(repo),
        "log": str(log_path),
        "state": "STARTED",
    }
    overhead.journal(journal, record)
    failures = []
    returncode = None
    try:
        with log_path.open("xb") as log:
            try:
                result = subprocess.run(
                    executed, cwd=repo, env=ENV, stdout=log, stderr=subprocess.STDOUT
                )
                returncode = result.returncode
            except OSError as error:
                failures.append("launch failed: " + str(error))
            log.flush()
            os.fsync(log.fileno())
    except OSError as error:
        failures.append("log failure: " + str(error))
    record.update(state="FINISHED", returncode=returncode)
    try:
        record["log_sha256"] = overhead.sha256(log_path)
    except OSError as error:
        failures.append("log hash failed: " + str(error))
    try:
        record["source_after_matches"] = overhead.source_identity(repo) == source
        if not record["source_after_matches"]:
            failures.append("candidate changed")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        record["source_after_matches"] = False
        failures.append("source check failed: " + str(error))
    if trace_exec:
        record["trace_status"] = "UNSUPPORTED"
        record["trace_reason"] = "missing process trace"
        trace_files = sorted(directory.glob(trace_path.name + ".*"))
        if trace_files:
            try:
                record["exec_traces"] = [
                    {"path": str(path), "sha256": overhead.sha256(path)}
                    for path in trace_files
                ]
                records = []
                for path in trace_files:
                    records.extend(
                        {
                            **entry,
                            "trace_path": str(path),
                            "pid": path.name.rsplit(".", 1)[-1],
                        }
                        for entry in executed_programs(path)
                    )
                record["executed_programs"] = records
                if records:
                    record["trace_status"] = "PARTIAL"
                    record["trace_reason"] = (
                        "kernel-loaded interpreters and complete child attachment are unproven; "
                        "global process order is unavailable"
                    )
                else:
                    record["trace_reason"] = (
                        "process traces contain no observed exec calls"
                    )
            except (OSError, ValueError) as error:
                record["trace_reason"] = "trace analysis failed: " + str(error)
    if failures:
        record["failure"] = "; ".join(failures)
    overhead.journal(journal, record)
    if returncode != 0 or failures:
        raise ValueError(
            "build command failed or candidate changed; inspect build journal"
        )


def build_plan(repo, root):
    repo, root = Path(repo), Path(root)
    plan = []
    for variant in ("ordinary", "instrumented"):
        for run in (1, 2):
            stage = root / f"{variant}-{run}"
            product, prefix, fixture = (
                stage / name for name in ("product", "prefix", "fixture")
            )
            configure = [
                "/usr/bin/cmake",
                "--preset",
                "clang",
                "-S",
                str(repo),
                "-B",
                str(product),
                "-DSCHED_FLOW_BUILD_URING=ON",
                "-DSCHED_FLOW_LIBURING_VERSION=2.15",
            ]
            fixture_configure = [
                "/usr/bin/cmake",
                "-S",
                str(repo / "benchmarks/perf-obs-02"),
                "-B",
                str(fixture),
                "-G",
                "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DCMAKE_CXX_COMPILER=clang++",
                f"-DCMAKE_PREFIX_PATH={prefix}",
            ]
            if variant == "instrumented":
                configure.append("-DSCHED_FLOW_PERF_OBS_02=ON")
                fixture_configure.append("-DPERF_OBS_02_RUNTIME_COUNTERS=ON")
            commands = [
                configure,
                [
                    "/usr/bin/cmake",
                    "--build",
                    str(product),
                    "--target",
                    "sched-flow-runtime",
                    "--parallel",
                    "3",
                ],
                ["/usr/bin/cmake", "--install", str(product), "--prefix", str(prefix)],
                fixture_configure,
                [
                    "/usr/bin/cmake",
                    "--build",
                    str(fixture),
                    "--target",
                    "perf-obs-02",
                    "--parallel",
                    "3",
                ],
            ]
            for index, command in enumerate(commands):
                trace = stage / f"{index:02d}-exec.trace"
                plan.append(
                    {
                        "command": command,
                        "cwd": str(repo),
                        "log": str(stage / f"{index:02d}.log"),
                        "executed_command": [
                            "/usr/bin/strace",
                            "-ff",
                            "-qq",
                            "-e",
                            "trace=execve,execveat",
                            "-s",
                            "4096",
                            "-o",
                            str(trace),
                            "--",
                            *command,
                        ],
                    }
                )
    return plan


def verify_journal(
    path, expected_sha256, root, expected_commands=20, expected_plan=None
):
    root = Path(root).resolve(strict=True)
    if overhead.sha256(path) != expected_sha256:
        raise ValueError("build journal hash mismatch")
    records = [
        json.loads(line) for line in Path(path).read_text().splitlines() if line.strip()
    ]
    if len(records) != expected_commands * 2:
        raise ValueError("build journal is incomplete")

    def checked_file(path_value, digest):
        file_path = Path(path_value).resolve(strict=True)
        if root not in file_path.parents or overhead.sha256(file_path) != digest:
            raise ValueError("build journal artifact mismatch")
        return file_path

    if expected_plan is not None and len(expected_plan) != expected_commands:
        raise ValueError("unexpected build plan length")
    seen_traces = set()
    for index, (start, finish) in enumerate(zip(records[::2], records[1::2])):
        if (
            start.get("state") != "STARTED"
            or finish.get("state") != "FINISHED"
            or any(
                start.get(key) != finish.get(key)
                for key in ("command", "executed_command", "cwd", "log")
            )
            or finish.get("returncode") != 0
            or finish.get("source_after_matches") is not True
            or finish.get("trace_status") != "PARTIAL"
            or not finish.get("exec_traces")
        ):
            raise ValueError("build journal contains a failed or inconsistent command")
        if expected_plan is not None and any(
            start.get(key) != value for key, value in expected_plan[index].items()
        ):
            raise ValueError("build command does not match the fixed plan")
        checked_file(finish["log"], finish["log_sha256"])
        observed = []
        for trace in finish["exec_traces"]:
            path_value = trace["path"]
            if expected_plan is not None:
                prefix = str(Path(finish["log"]).with_suffix("")) + "-exec.trace."
                if (
                    not path_value.startswith(prefix)
                    or not path_value[len(prefix) :].isdigit()
                    or path_value in seen_traces
                ):
                    raise ValueError("trace does not belong to its build command")
                seen_traces.add(path_value)
            checked_file(path_value, trace["sha256"])
            observed.extend(
                {
                    **entry,
                    "trace_path": path_value,
                    "pid": Path(path_value).name.rsplit(".", 1)[-1],
                }
                for entry in executed_programs(Path(path_value))
            )
        if observed != finish.get("executed_programs"):
            raise ValueError("build process observations changed")
    return {"commands": expected_commands, "trace_status": "PARTIAL"}


def compare_libraries(fixtures):
    labels = ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
    if set(fixtures) != set(labels):
        raise ValueError("four independent fixtures are required")
    baseline = fixtures[labels[0]]["dynamic_libraries"]
    if any(fixtures[label]["dynamic_libraries"] != baseline for label in labels[1:]):
        raise ValueError("fixtures resolve different dynamic libraries")


def compare_generated(fixtures, roots):
    maps = {}
    for label, item in fixtures.items():
        root = Path(roots[label])
        generated = {}
        for group in item["dependencies"].values():
            for entry in group["files"]:
                path = Path(entry["path"])
                if root not in path.parents:
                    continue
                relative = str(path.relative_to(root))
                if relative in generated and generated[relative] != entry["sha256"]:
                    raise ValueError("generated input changed within a build")
                generated[relative] = entry["sha256"]
        if not generated:
            raise ValueError("no generated dependencies were captured")
        maps[label] = generated
    for variant in ("ordinary", "instrumented"):
        if maps[f"{variant}-1"] != maps[f"{variant}-2"]:
            raise ValueError("generated dependencies differ between clean builds")
    return {
        variant: {
            "count": len(maps[f"{variant}-1"]),
            "sha256": hashlib.sha256(
                json.dumps(maps[f"{variant}-1"], sort_keys=True).encode()
            ).hexdigest(),
        }
        for variant in ("ordinary", "instrumented")
    }


def parse_driver_programs(text):
    programs = []
    for line in text.splitlines():
        if not line.lstrip().startswith('"'):
            continue
        argv = shlex.split(line)
        executable = Path(argv[0])
        if not executable.is_absolute() or not os.access(executable, os.X_OK):
            raise ValueError("driver trace contains an unresolved program")
        resolved = str(executable.resolve(strict=True))
        programs.append(
            {
                "path": str(executable),
                "resolved": resolved,
                "sha256": overhead.sha256(resolved),
                "argv": argv,
            }
        )
    if not programs:
        raise ValueError("compiler driver did not reveal invoked programs")
    return programs


def driver_trace(command, build_dir, output):
    tokens = shlex.split(command)
    if tokens[:2] == [":", "&&"] and tokens[-2:] == ["&&", ":"]:
        tokens = tokens[2:-2]
    if not tokens or "&&" in tokens or not Path(tokens[0]).is_absolute():
        raise ValueError("unexpected compiler driver command")
    result = subprocess.run(
        [tokens[0], "-###", *tokens[1:]],
        cwd=build_dir,
        env=ENV,
        capture_output=True,
        text=True,
        check=True,
    )
    programs = parse_driver_programs(result.stderr)
    with output.open("x", encoding="utf-8") as stream:
        stream.write(result.stderr)
        stream.flush()
        os.fsync(stream.fileno())
    return {
        "raw_path": str(output),
        "raw_sha256": overhead.sha256(output),
        "programs": programs,
    }


def parse_dependencies(text, build_dir):
    files = set()
    targets = 0
    for line in text.splitlines():
        if line.startswith("    "):
            path = Path(line.strip())
            files.add(
                str(
                    (path if path.is_absolute() else build_dir / path).resolve(
                        strict=True
                    )
                )
            )
        elif "#deps" in line:
            if not line.endswith("(VALID)"):
                raise ValueError("Ninja dependency database contains stale entries")
            targets += 1
    if not targets or not files:
        raise ValueError("Ninja dependency database is empty")
    return {
        "targets": targets,
        "files": [
            {"path": path, "sha256": overhead.sha256(path)} for path in sorted(files)
        ],
    }


def capture_dependencies(build_dir, output):
    result = subprocess.run(
        ["/usr/bin/ninja", "-C", str(build_dir), "-t", "deps"],
        env=ENV,
        capture_output=True,
        text=True,
        check=True,
    )
    parsed = parse_dependencies(result.stdout, build_dir)
    with output.open("x", encoding="utf-8") as stream:
        stream.write(result.stdout)
        stream.flush()
        os.fsync(stream.fileno())
    return {"raw_path": str(output), "raw_sha256": overhead.sha256(output), **parsed}


def compare_commands(command_sets, roots, repo, target):
    """Compare full generated command argv, except declared diagnostic inputs."""
    labels = ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
    if set(command_sets) != set(labels) or set(roots) != set(labels):
        raise ValueError("four independent command sets are required")
    if target not in ("product", "fixture"):
        raise ValueError("unknown command target")
    macro = (
        "-DSCHED_FLOW_PERF_OBS_02"
        if target == "product"
        else "-DPERF_OBS_02_RUNTIME_COUNTERS"
    )
    extra_source = str(Path(repo) / "src/memory/diagnostic/perf.cpp")
    extra_object = "src/memory/CMakeFiles/sched-flow-memory.dir/diagnostic/perf.cpp.o"
    signatures = {}
    for label in labels:
        instrumented = label.startswith("instrumented")
        normalized = []
        extra_count = 0
        extra_object_count = 0
        macro_count = 0
        extra_compile = None
        account_compile = None
        for command in command_sets[label]:
            tokens = shlex.split(command)
            if any(token.startswith("@") for token in tokens):
                raise ValueError(
                    "response-file commands require separate input provenance"
                )
            source = None
            if "-c" in tokens:
                index = tokens.index("-c")
                if (
                    index + 1 >= len(tokens)
                    or "-MT" not in tokens
                    or tokens.index("-MT") + 1 >= len(tokens)
                ):
                    raise ValueError("compiler command lacks its source or target")
                source = tokens[index + 1]
                object_target = tokens[tokens.index("-MT") + 1]
                expected_macro = target == "fixture" or object_target.startswith(
                    (
                        "src/memory/CMakeFiles/sched-flow-memory.dir/",
                        "src/cpu/workers/CMakeFiles/sched-flow-hosted.dir/",
                    )
                )
            else:
                expected_macro = False
            if tokens.count(macro) != int(instrumented and expected_macro):
                raise ValueError("diagnostic macro placement does not match target")
            if macro in tokens:
                macro_count += 1
            if source == extra_source:
                if target != "product" or not instrumented:
                    raise ValueError("unexpected diagnostic source")
                extra_count += 1
                extra_compile = tuple(
                    token.replace("diagnostic/perf.cpp", "account.cpp")
                    for token in tokens
                )
                continue
            if source == str(Path(repo) / "src/memory/account.cpp"):
                account_compile = tuple(tokens)
            if macro in tokens:
                tokens = [token for token in tokens if token != macro]
            if extra_object in tokens:
                if (
                    target != "product"
                    or not instrumented
                    or not any(token.endswith("llvm-ar") for token in tokens)
                ):
                    raise ValueError("unexpected diagnostic object")
                extra_object_count += tokens.count(extra_object)
                tokens = [token for token in tokens if token != extra_object]
            normalized.append(
                tuple(token.replace(roots[label], "<BUILD>") for token in tokens)
            )
        if target == "product" and (
            extra_count != int(instrumented) or extra_object_count != int(instrumented)
        ):
            raise ValueError(
                "diagnostic source or archive count does not match variant"
            )
        if instrumented and target == "product" and extra_compile != account_compile:
            raise ValueError(
                "diagnostic source command differs from memory target template"
            )
        if instrumented and macro_count == 0:
            raise ValueError("instrumented macro missing")
        signatures[label] = Counter(normalized)
    if any(signatures[label] != signatures[labels[0]] for label in labels[1:]):
        raise ValueError(
            "compiler, archiver or linker commands differ beyond diagnostic inputs"
        )
    canonical = sorted(
        (list(command), count) for command, count in signatures[labels[0]].items()
    )
    digest = hashlib.sha256(
        json.dumps(canonical, separators=(",", ":")).encode()
    ).hexdigest()
    return {
        "status": "MATCHED",
        "normalized_sha256": digest,
        "command_count": sum(signatures[labels[0]].values()),
    }


def collect(out):
    repo = Path(__file__).resolve().parents[2]
    source = overhead.source_identity(repo)
    if source["head"] != "b85c813c99dbea19683d7404c73eb74452b619c3":
        raise ValueError("candidate is not based on the requested revision")
    root = Path(out).resolve()
    root.mkdir(parents=True, exist_ok=False)
    tools = {name: executable_identity(name) for name in TOOLS}
    fixtures = {}
    with (root / "builds.jsonl").open("x", encoding="utf-8") as journal:
        for variant in ("ordinary", "instrumented"):
            for run in (1, 2):
                label = f"{variant}-{run}"
                stage = root / label
                stage.mkdir()
                product, prefix, fixture = (
                    stage / name for name in ("product", "prefix", "fixture")
                )
                configure = [
                    "/usr/bin/cmake",
                    "--preset",
                    "clang",
                    "-S",
                    str(repo),
                    "-B",
                    str(product),
                    "-DSCHED_FLOW_BUILD_URING=ON",
                    "-DSCHED_FLOW_LIBURING_VERSION=2.15",
                ]
                if variant == "instrumented":
                    configure.append("-DSCHED_FLOW_PERF_OBS_02=ON")
                fixture_configure = [
                    "/usr/bin/cmake",
                    "-S",
                    str(repo / "benchmarks/perf-obs-02"),
                    "-B",
                    str(fixture),
                    "-G",
                    "Ninja",
                    "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_CXX_COMPILER=clang++",
                    f"-DCMAKE_PREFIX_PATH={prefix}",
                ]
                if variant == "instrumented":
                    fixture_configure.append("-DPERF_OBS_02_RUNTIME_COUNTERS=ON")
                commands = [
                    configure,
                    [
                        "/usr/bin/cmake",
                        "--build",
                        str(product),
                        "--target",
                        "sched-flow-runtime",
                        "--parallel",
                        "3",
                    ],
                    [
                        "/usr/bin/cmake",
                        "--install",
                        str(product),
                        "--prefix",
                        str(prefix),
                    ],
                    fixture_configure,
                    [
                        "/usr/bin/cmake",
                        "--build",
                        str(fixture),
                        "--target",
                        "perf-obs-02",
                        "--parallel",
                        "3",
                    ],
                ]
                for command in commands:
                    run_command(command, stage, source, repo, journal, trace_exec=True)
                binary = fixture / "perf-obs-02"
                fixture_commands = overhead.build_commands(fixture, "perf-obs-02")
                compile_commands = [cmd for cmd in fixture_commands if " -c " in cmd]
                link_commands = [cmd for cmd in fixture_commands if " -c " not in cmd]
                if len(compile_commands) != 1 or len(link_commands) != 1:
                    raise ValueError("unexpected fixture build command graph")
                traces = {
                    "compile": driver_trace(
                        compile_commands[0], fixture, stage / "compile-trace.txt"
                    ),
                    "link": driver_trace(
                        link_commands[0], fixture, stage / "link-trace.txt"
                    ),
                }
                fixtures[label] = {
                    "path": str(binary),
                    "sha256": overhead.sha256(binary),
                    "product_build": str(product),
                    "fixture_build": str(fixture),
                    "dynamic_libraries": dynamic_libraries(binary),
                    "driver_traces": traces,
                    "dependencies": {
                        "product": capture_dependencies(
                            product, stage / "product-deps.txt"
                        ),
                        "fixture": capture_dependencies(
                            fixture, stage / "fixture-deps.txt"
                        ),
                    },
                }
    if overhead.source_identity(repo) != source:
        raise ValueError("candidate changed during build")
    if any(
        fixtures[f"{kind}-1"]["sha256"] != fixtures[f"{kind}-2"]["sha256"]
        for kind in ("ordinary", "instrumented")
    ):
        raise ValueError("independently built binaries differ")
    compare_libraries(fixtures)
    for item in fixtures.values():
        for trace in item["driver_traces"].values():
            for program in trace["programs"]:
                if overhead.sha256(program["resolved"]) != program["sha256"]:
                    raise ValueError("compiler driver program changed during builds")
    external = {}
    for item in fixtures.values():
        for group in item["dependencies"].values():
            for dependency in group["files"]:
                path = Path(dependency["path"])
                if root in path.parents or repo in path.parents:
                    continue
                if path in external and external[path] != dependency["sha256"]:
                    raise ValueError("external build input changed between builds")
                external[path] = dependency["sha256"]
    if any(overhead.sha256(path) != digest for path, digest in external.items()):
        raise ValueError("external build input changed during evidence collection")
    if tools != {name: executable_identity(name) for name in TOOLS}:
        raise ValueError("a build tool changed during builds")
    commands = {
        label: {
            "product": overhead.build_commands(
                item["product_build"], "sched-flow-runtime"
            ),
            "fixture": overhead.build_commands(item["fixture_build"], "perf-obs-02"),
        }
        for label, item in fixtures.items()
    }
    product_flags = overhead.matched_flags(
        commands["ordinary-1"]["product"], commands["instrumented-1"]["product"]
    )
    fixture_flags = overhead.matched_flags(
        commands["ordinary-1"]["fixture"], commands["instrumented-1"]["fixture"]
    )
    roots = {label: str(root / label) for label in fixtures}
    generated_inputs = compare_generated(fixtures, roots)
    complete_commands = {
        target: compare_commands(
            {label: value[target] for label, value in commands.items()},
            roots,
            str(repo),
            target,
        )
        for target in ("product", "fixture")
    }
    result = {
        "schema": "perf-obs-02-build-evidence-v1",
        "release_eligible": False,
        "source": source,
        "environment": ENV,
        "tools": tools,
        "fixtures": fixtures,
        "build_commands": commands,
        "matched_product_flags": product_flags,
        "matched_fixture_flags": fixture_flags,
        "matched_complete_commands": complete_commands,
        "generated_inputs": generated_inputs,
        "journal_sha256": overhead.sha256(root / "builds.jsonl"),
        "limitations": [
            "exec syscall traces omit kernel-loaded interpreters; executable hashes are post-execution snapshots",
            "compiler -### traces are post-build predictions",
            "complete build input closure and host cgroup ancestry remain unverified",
        ],
        "status": "REQUIRES_INDEPENDENT_REVIEW",
    }
    path = root / "build-evidence.json"
    with path.open("x", encoding="utf-8") as stream:
        json.dump(result, stream, sort_keys=True, indent=2)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    print(overhead.sha256(path), path)


def verify_library_records(libraries):
    if not isinstance(libraries, list) or not libraries:
        raise ValueError("dynamic library list is empty")
    names = set()
    actual = 0
    for library in libraries:
        name = library.get("name")
        if not isinstance(name, str) or not name or name in names:
            raise ValueError("invalid or duplicate library name")
        names.add(name)
        if library.get("status") == "KERNEL_PROVIDED":
            if library != {"name": "linux-vdso", "status": "KERNEL_PROVIDED"}:
                raise ValueError("unrecognized kernel-provided library")
            continue
        if set(library) != {"name", "path", "resolved", "sha256"}:
            raise ValueError("invalid library record")
        if (
            not Path(library["path"]).is_absolute()
            or str(Path(library["path"]).resolve(strict=True)) != library["resolved"]
            or overhead.sha256(library["resolved"]) != library["sha256"]
        ):
            raise ValueError("recorded dynamic library changed")
        actual += 1
    if "linux-vdso" not in names or not actual:
        raise ValueError("dynamic library list is incomplete")


def verify_dependency_record(group, build_dir, root):
    raw = Path(group["raw_path"]).resolve(strict=True)
    if (
        Path(root).resolve(strict=True) not in raw.parents
        or overhead.sha256(raw) != group["raw_sha256"]
    ):
        raise ValueError("dependency record changed")
    parsed = parse_dependencies(raw.read_text(), build_dir)
    if parsed != {"targets": group["targets"], "files": group["files"]}:
        raise ValueError("dependency entries differ from the raw record")


def verify_driver_record(trace, root):
    raw = Path(trace["raw_path"]).resolve(strict=True)
    if (
        Path(root).resolve(strict=True) not in raw.parents
        or overhead.sha256(raw) != trace["raw_sha256"]
    ):
        raise ValueError("driver trace changed")
    if parse_driver_programs(raw.read_text()) != trace["programs"]:
        raise ValueError("driver program entries differ from the raw trace")


def verify_driver_records(traces, stage, root):
    if set(traces) != {"compile", "link"}:
        raise ValueError("missing compiler driver traces")
    for name, trace in traces.items():
        if trace["raw_path"] != str(Path(stage) / (name + "-trace.txt")):
            raise ValueError("driver trace belongs to another stage")
        verify_driver_record(trace, root)


def verify_build_record(path, expected_sha256, repo):
    """Recheck a pinned record; a match does not authorize an experiment."""
    path = Path(path).resolve(strict=True)
    root = path.parent
    repo = Path(repo).resolve(strict=True)
    if overhead.sha256(path) != expected_sha256:
        raise ValueError("build evidence hash mismatch")
    try:
        record = json.loads(path.read_text())
        if (
            record["schema"] != "perf-obs-02-build-evidence-v1"
            or record["release_eligible"] is not False
            or record["status"] != "REQUIRES_INDEPENDENT_REVIEW"
            or record["source"]["head"] != "b85c813c99dbea19683d7404c73eb74452b619c3"
            or overhead.source_identity(repo) != record["source"]
        ):
            raise ValueError("build evidence identity or source mismatch")
        journal = verify_journal(
            root / "builds.jsonl",
            record["journal_sha256"],
            root,
            expected_plan=build_plan(repo, root),
        )
        if record["environment"] != ENV:
            raise ValueError("build environment changed")
        verify_tool_files(record["tools"])
        if record["tools"] != {name: executable_identity(name) for name in TOOLS}:
            raise ValueError("build tool version changed")
        fixtures = record["fixtures"]
        labels = ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
        if set(fixtures) != set(labels):
            raise ValueError("build evidence lacks four variants")
        commands = {}
        for label in labels:
            item = fixtures[label]
            stage = root / label
            product = stage / "product"
            fixture = stage / "fixture"
            if (
                item["product_build"] != str(product)
                or item["fixture_build"] != str(fixture)
                or item["path"] != str(fixture / "perf-obs-02")
                or overhead.sha256(item["path"]) != item["sha256"]
            ):
                raise ValueError("fixture binary identity changed")
            verify_library_records(item["dynamic_libraries"])
            for name, group in item["dependencies"].items():
                if name not in ("product", "fixture"):
                    raise ValueError("unexpected dependency group")
                verify_dependency_record(
                    group, product if name == "product" else fixture, root
                )
            if set(item["dependencies"]) != {"product", "fixture"}:
                raise ValueError("missing dependency group")
            verify_driver_records(item["driver_traces"], stage, root)
            commands[label] = {}
            for target, directory, name in (
                ("product", product, "sched-flow-runtime"),
                ("fixture", fixture, "perf-obs-02"),
            ):
                output = subprocess.check_output(
                    ["/usr/bin/ninja", "-C", str(directory), "-t", "commands", name],
                    env=ENV,
                    text=True,
                )
                commands[label][target] = output.splitlines()
        if commands != record["build_commands"]:
            raise ValueError("build commands changed")
        if (
            overhead.matched_flags(
                commands["ordinary-1"]["product"], commands["instrumented-1"]["product"]
            )
            != record["matched_product_flags"]
            or overhead.matched_flags(
                commands["ordinary-1"]["fixture"], commands["instrumented-1"]["fixture"]
            )
            != record["matched_fixture_flags"]
        ):
            raise ValueError("recorded flag summaries changed")
        if any(
            fixtures[f"{kind}-1"]["sha256"] != fixtures[f"{kind}-2"]["sha256"]
            for kind in ("ordinary", "instrumented")
        ):
            raise ValueError("independent binary hashes differ")
        compare_libraries(fixtures)
        roots = {label: str(root / label) for label in labels}
        if compare_generated(fixtures, roots) != record["generated_inputs"]:
            raise ValueError("generated input summary changed")
        for target in ("product", "fixture"):
            result = compare_commands(
                {label: commands[label][target] for label in labels},
                roots,
                str(repo),
                target,
            )
            if result != record["matched_complete_commands"][target]:
                raise ValueError("normalized command summary changed")
        verify_tool_files(record["tools"])
        required_limitations = {
            "exec syscall traces omit kernel-loaded interpreters; executable hashes are post-execution snapshots",
            "compiler -### traces are post-build predictions",
            "complete build input closure and host cgroup ancestry remain unverified",
        }
        if not required_limitations <= set(record["limitations"]):
            raise ValueError("required provenance limitations are missing")
        if overhead.source_identity(repo) != record["source"]:
            raise ValueError("candidate changed during verification")
    except (KeyError, TypeError, json.JSONDecodeError) as error:
        raise ValueError("malformed build evidence: " + str(error)) from error
    return {
        "status": "PARTIAL_VERIFIED",
        "release_eligible": False,
        "authorizes_run": False,
        "evidence_sha256": expected_sha256,
        "journal": journal,
        "limitations": record["limitations"]
        + [
            "verification requires a trusted local environment and independently authenticated evidence hash",
            "file hashes do not prove files remained unchanged between checks",
            "recorded libraries are rehashed but list completeness and current loader resolution are not verified",
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_mutually_exclusive_group(required=True)
    actions.add_argument("--out")
    actions.add_argument("--verify")
    parser.add_argument("--sha256")
    args = parser.parse_args()
    if args.out:
        if args.sha256:
            parser.error("--sha256 applies only with --verify")
        collect(args.out)
    else:
        if not args.sha256:
            parser.error("--verify requires --sha256")
        repo = Path(__file__).resolve().parents[2]
        print(
            json.dumps(
                verify_build_record(args.verify, args.sha256, repo), sort_keys=True
            )
        )


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        sys.exit(1)
