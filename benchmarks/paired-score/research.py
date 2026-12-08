"""Run a local native CPU experiment against a frozen paired-score plan."""

import argparse
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import signal
import stat
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from hardware import discover, discover_cpu_scope, read
from profiling import read_native_capture, native_command, resource_snapshot
from release_artifacts import digest, encode, file_digest, git, require
from release_preflight import CPU, work_digest
from score import (
    ARMS,
    decode_json,
    load_pair,
    score,
    validate_plan,
    validate_research_adaptive,
)


@contextmanager
def measurement_lock(path, *, timeout=0):
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        info = os.fstat(fd)
        require(stat.S_ISREG(info.st_mode), "measurement lock must be a regular file")
        deadline = time.monotonic() + timeout
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise
                time.sleep(min(remaining, 0.1))
        current = path.stat()
        require(
            (current.st_dev, current.st_ino) == (info.st_dev, info.st_ino),
            "measurement lock inode changed",
        )
        yield {"path": str(path), "device": info.st_dev, "inode": info.st_ino}
    finally:
        os.close(fd)


def write_json(path, value, *, default=None):
    with path.open("xb") as stream:
        stream.write(
            json.dumps(value, sort_keys=True, allow_nan=False, default=default).encode()
            + b"\n"
        )


def bind(path, sha256):
    path = path.resolve(strict=True)
    require(file_digest(path) == sha256, f"artifact digest differs: {path}")
    return path


def read_pinned(path, sha256):
    raw = path.read_bytes()
    require(digest(raw) == sha256, f"artifact digest differs: {path}")
    return raw


def validated_capture(trace, phase, role):
    raw = decode_json(trace.read_bytes())
    if phase != "measurement":
        require(
            raw.get("status") == "development" and raw.get("capture_gate_pass") is True,
            f"{phase} {role} failed native capture gate: {raw.get('reason') or 'trace loss, incomplete work or producer lag'}",
        )
    require(
        all(
            type(raw.get("resources", {}).get(key)) is int and raw["resources"][key] > 0
            for key in ("pre_serialization_cpu_ns", "peak_process_rss_bytes")
        ),
        f"{phase} {role} missing or invalid required process telemetry",
    )


def collect_ledgers(slots, sources, directory, output):
    seeds, inputs, paths = set(), set(), {}
    require(set(sources) == {slot["id"] for slot in slots}, "ledger index differs")
    for slot in slots:
        name = slot["id"]
        raw = (directory / sources[name]).read_bytes()
        ledger = decode_json(raw)
        CPU.validate_ledger(ledger)
        effective = work_digest(ledger)
        seed = slot["seed"]
        require(
            type(seed) is int
            and seed == ledger["seed"]
            and slot["ledger_sha256"] == digest(raw),
            "ledger differs from its pin",
        )
        require(seed not in seeds and effective not in inputs, "cohort input reused")
        seeds.add(seed)
        inputs.add(effective)
        path = output / f"ledger-{len(paths):03}.json"
        path.write_bytes(raw)
        paths[name] = path
    return paths


def launch(argv, stdout, stderr, timeout, *, env=None):
    pending_signal = None

    def request_stop(signum, _frame):
        nonlocal pending_signal
        pending_signal = signum

    signals = (signal.SIGINT, signal.SIGTERM)
    handlers = {signum: signal.getsignal(signum) for signum in signals}
    try:
        for signum in signals:
            signal.signal(signum, request_stop)
        with stdout.open("xb") as out, stderr.open("xb") as err:
            child = subprocess.Popen(
                argv, stdout=out, stderr=err, start_new_session=True, env=env
            )
            try:
                deadline = time.monotonic() + timeout
                while pending_signal is None:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise subprocess.TimeoutExpired(argv, timeout)
                    try:
                        status = child.wait(timeout=min(remaining, 0.1))
                    except subprocess.TimeoutExpired:
                        continue
                    if pending_signal is None:
                        return status
                raise InterruptedError(f"interrupted by signal {pending_signal}")
            except BaseException:
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                child.wait()
                raise
    finally:
        for signum, handler in handlers.items():
            signal.signal(signum, handler)


def stable_environment():
    root = Path("/")
    return {
        "cpu_scope": discover_cpu_scope(root, os.sched_getaffinity(0)),
        "boot_id": read(root, "proc/sys/kernel/random/boot_id"),
        "clocksource": read(
            root, "sys/devices/system/clocksource/clocksource0/current_clocksource"
        ),
    }


def run_pair(slot, ledger, phase, index, state):
    plan, config, output, evidence = state
    entry = {"ledger": ledger.name, "order": slot["order"]}
    order = ARMS if slot["order"] == "fixed-first" else ARMS[::-1]
    for role in order:
        require(
            stable_environment() == evidence["environment"]["frozen"],
            "environment drift",
        )
        arm = config["arms"][role]
        binary = bind(Path(arm["path"]), arm["sha256"])
        name = f"{phase}-{index:03}-{role}"
        trace = output / f"{name}.json"
        stderr = output / f"{name}.stderr"
        argv = [
            sys.executable,
            "-B",
            str(ROOT / "cpu-workloads/cpu_workloads.py"),
            "replay",
            str(ledger),
            str(binary),
            *arm["options"],
        ]
        counters = output / f"{name}.counters.json"
        if config.get("native_profiler") and phase == "diagnostic":
            profiler = config["native_profiler"]
            argv = native_command(
                bind(Path(profiler["path"]), profiler["sha256"]), counters, argv
            )
        execution = {
            "phase": phase,
            "slot": slot["id"],
            "role": role,
            "argv": argv,
            "started_monotonic_ns": time.monotonic_ns(),
            "before": resource_snapshot(),
            "instrumentation": (
                "native-process-tree" if argv[0] != sys.executable else "off"
            ),
        }
        try:
            code = launch(argv, trace, stderr, 35)
            execution["exit_code"] = code
        finally:
            execution["finished_monotonic_ns"] = time.monotonic_ns()
            execution["duration_ns"] = (
                execution["finished_monotonic_ns"] - execution["started_monotonic_ns"]
            )
            execution["after"] = resource_snapshot()
            if trace.exists():
                execution["trace_sha256"] = file_digest(trace)
            if stderr.exists():
                execution["stderr_sha256"] = file_digest(stderr)
            if counters.exists():
                execution["profiling"] = read_native_capture(counters)
                execution["counters_sha256"] = file_digest(counters)
            write_json(output / f"{name}.execution.json", execution)
        require(
            stable_environment() == evidence["environment"]["frozen"],
            "environment drift",
        )
        bind(binary, arm["sha256"])
        if code == 2 and trace.stat().st_size:
            raw = decode_json(trace.read_bytes())
            if raw.get("status") == "unsupported":
                raise Unsupported(raw.get("reason", "native fixture unsupported"))
        require(code == 0, f"{phase} {role} exited {code}")
        validated_capture(trace, phase, role)
        entry[role] = {"path": trace.name, "sha256": execution["trace_sha256"]}
    return entry


class Unsupported(ValueError):
    pass


def execute(args, evidence):
    output = args.out.resolve()
    with measurement_lock(args.lock, timeout=args.lock_wait_seconds) as lock:
        raw = args.config.read_bytes()
        require(
            digest(raw) == args.config_sha256,
            "configuration differs from independent pin",
        )
        config = decode_json(raw)
        require(config["schema_version"] == 1, "unknown research configuration")
        require(set(config["arms"]) == set(ARMS), "declare both arm identities")
        directory = args.config.resolve().parent
        plan_bytes = read_pinned(directory / config["plan"], config["plan_sha256"])
        plan = decode_json(plan_bytes)
        require(plan["adapter"] == "native-cpu", "research runner requires native-cpu")
        validate_plan(plan)
        profile = config.get("research_profile")
        require(profile in (None, "adaptive-prefetch-v1"), "unknown research profile")
        adaptive = profile == "adaptive-prefetch-v1"
        if adaptive:
            validate_research_adaptive(plan)
        calibration = config["calibration"]
        validate_plan(
            plan | {"primary": [calibration, *plan["primary"]], "reserve": []}
        )
        slots = plan["primary"] + plan["reserve"]
        ledgers = collect_ledgers(
            [calibration, *slots], config["ledgers"], directory, output
        )
        for arm in config["arms"].values():
            bind(Path(arm["path"]), arm["sha256"])
        build_record = config["build_record"]
        build_bytes = read_pinned(
            directory / build_record["path"], build_record["sha256"]
        )
        (output / "build-record.json").write_bytes(build_bytes)
        capability_path = output / "hardware.json"
        hardware = discover()
        write_json(capability_path, hardware)
        evidence.update(
            experiment_id=config["experiment_id"],
            git_commit=git(ROOT.parent, "rev-parse", "HEAD"),
            benchmark=plan["case"],
            policy=plan["contrast"],
            workload_seed=calibration["seed"],
            workload_ledger_digest=digest(
                encode([slot["ledger_sha256"] for slot in [calibration, *slots]])
            ),
            configuration=config,
            build={"arms": config["arms"], "toolchain_sha256": build_record["sha256"]},
            hardware=hardware,
            hardware_sha256=file_digest(capability_path),
            software={"python": sys.version, "clock": "CLOCK_MONOTONIC"},
            environment={"lock": lock, "frozen": stable_environment()},
        )
        state = (plan, config, output, evidence)
        if args.mode == "diagnostic":
            run_pair(calibration, ledgers[calibration["id"]], "diagnostic", 0, state)
            evidence["qualification"] = {
                "status": "NOT_RUN",
                "reason": "diagnostic mode",
            }
            return
        ledger = ledgers[calibration["id"]]
        for index, phase in enumerate(("qualification", "calibration")):
            receipt = run_pair(calibration, ledger, phase, index, state)
            audit = load_pair(
                calibration, receipt, plan, output, research_adaptive=adaptive
            )
            write_json(output / f"{phase}.json", audit, default=float)
            require(
                audit["status"] == "observed"
                and not any(arm["hard_failures"] for arm in audit["arms"].values()),
                f"{phase} rejected by paired scorer",
            )
        freeze = output / "frozen-config.json"
        freeze.write_bytes(raw)
        evidence["qualification"] = {
            "status": "PASS",
            "configuration_sha256": digest(raw),
        }
        evidence["correctness"] = {
            "status": "PASS",
            "scope": "qualification and calibration",
        }
        if args.mode == "qualification":
            return
        score_plan = output / "score-plan.json"
        score_plan.write_bytes(plan_bytes)
        receipts = {
            "format": "paired-score-receipts-v1",
            "plan_sha256": config["plan_sha256"],
            "pairs": {},
        }
        try:
            for index, slot in enumerate(slots):
                evidence["measurements"]["attempted_pairs"] += 1
                receipts["pairs"][slot["id"]] = run_pair(
                    slot, ledgers[slot["id"]], "measurement", index, state
                )
        finally:
            evidence["measurements"]["completed_pair_receipts"] = len(receipts["pairs"])
            write_json(output / "score-receipts.json", receipts)
        if adaptive:
            report = score(plan, receipts, output, research_adaptive=True)
            report["sources"] = {
                "plan": {
                    "path": score_plan.name,
                    "sha256": config["plan_sha256"],
                    "independently_pinned": True,
                },
                "receipts": {
                    "path": "score-receipts.json",
                    "sha256": file_digest(output / "score-receipts.json"),
                },
            }
            write_json(output / "score-report.json", report, default=float)
            evidence["statistical_evaluation"] = {
                "status": report["status"].upper(),
                "report_sha256": file_digest(output / "score-report.json"),
            }
            return
        status = launch(
            [
                sys.executable,
                "-B",
                str(Path(__file__).with_name("score.py")),
                str(score_plan),
                str(output / "score-receipts.json"),
                "--plan-sha256",
                config["plan_sha256"],
            ],
            output / "score-report.json",
            output / "score.stderr",
            60,
        )
        require(status in (0, 1, 3), "offline scorer could not evaluate receipts")
        evidence["statistical_evaluation"] = {
            "status": {0: "PASS", 1: "FAIL", 3: "INCONCLUSIVE"}[status],
            "report_sha256": file_digest(output / "score-report.json"),
        }


def interrupt(signum, frame):
    raise InterruptedError(f"interrupted by signal {signum}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path)
    parser.add_argument("--config-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement", "diagnostic"), required=True
    )
    parser.add_argument(
        "--lock", type=Path, default=Path("/tmp/sched-flow-performance.lock")
    )
    parser.add_argument("--lock-wait-seconds", type=int, default=0)
    args = parser.parse_args()
    if not 0 <= args.lock_wait_seconds <= 3600:
        parser.error("--lock-wait-seconds must be between 0 and 3600")
    require(
        args.lock.is_absolute(),
        "use an absolute host lock path shared across worktrees",
    )
    args.out.mkdir()
    signal.signal(signal.SIGTERM, interrupt)
    evidence = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "qualification": {"status": "NOT_RUN"},
        "statistical_evaluation": {"status": "NOT_RUN"},
        "correctness": {"status": "NOT_RUN"},
        "measurements": {
            "attempted_pairs": 0,
            "completed_pair_receipts": 0,
            "independent_unit": "fresh paired processes",
            "clock": "CLOCK_MONOTONIC",
            "execution_duration_unit": "ns",
        },
        "hardware_counters": {
            "status": "unavailable",
            "reason": (
                "see diagnostic execution sidecars"
                if args.mode == "diagnostic"
                else "profiling-disabled"
            ),
        },
        "resource_usage": {"scope": "per-execution sidecars and benchmark traces"},
        "telemetry": {"scope": "per-execution sidecars", "schema_version": 1},
    }
    try:
        execute(args, evidence)
    except Unsupported as error:
        evidence["execution"] = {"status": "UNSUPPORTED", "reason": str(error)}
    except BlockingIOError:
        evidence["execution"] = {
            "status": "NOT_RUN",
            "reason": "host measurement lock busy",
        }
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
        KeyboardInterrupt,
    ) as error:
        evidence["execution"] = {
            "status": "INVALID",
            "reason": str(error) or "interrupted",
        }
    else:
        evidence["execution"] = {"status": "PASS"}
    finally:
        evidence["artifacts"] = {
            path.name: file_digest(path)
            for path in sorted(args.out.iterdir())
            if path.is_file()
        }
        write_json(args.out / "evidence.json", evidence)
    if evidence["execution"]["status"] != "PASS":
        return 2
    return {"PASS": 0, "FAIL": 1, "INCONCLUSIVE": 3, "NOT_RUN": 0}[
        evidence["statistical_evaluation"]["status"]
    ]


if __name__ == "__main__":
    raise SystemExit(main())
