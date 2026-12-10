"""Compare pinned local reference adapters with identical work and placement."""

import argparse
from fractions import Fraction
from functools import lru_cache
from pathlib import Path
import subprocess
import sys

from capacity_plan import discover, effective_placement

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))
from research import (
    bind,
    decode_json,
    digest,
    file_digest,
    launch,
    measurement_lock,
    read_pinned,
    stable_environment,
    write_json,
)
from score import GUARDRAILS, compare_metric

SIZES = (16, 32, 64, 128, 256, 512, 1024, 2048, 4096)


class Unsupported(ValueError):
    pass


def expected_vector(worker, rounds, seed):
    return {
        "operations": rounds * 4096,
        "witness": sum((i + seed + worker * 17) % 1024 + rounds for i in range(4096)),
    }


def expected_work(worker, rounds, seed):
    operations = rounds * 32
    requested = witness = 0
    for index in range(operations):
        requested += SIZES[(7 * index + 3 * worker + seed) % len(SIZES)]
        tag = (index + 17 * worker + seed) % 251
        witness += tag + (tag ^ 0xA5)
    return {"operations": operations, "requested_bytes": requested, "witness": witness}


@lru_cache(maxsize=256)
def expected_tasks(worker, operations, seed):
    mask = (1 << 64) - 1
    witness = 0
    for ordinal in range(operations):
        value = seed + worker * operations + ordinal
        for step in range(128):
            value ^= 0x9E3779B97F4A7C15
            value = (((value << 11) | (value >> 53)) + step) & mask
        witness ^= value
    return {"operations": operations, "witness": witness}


def verify(row, arm, cpus, rounds, seed, free_mode="local"):
    (component,) = set(arm) & {"allocator", "scheduler", "vector"}
    quantity = "operations_per_worker" if component == "scheduler" else "rounds"
    expected = {
        "schema_version": 1,
        component: arm[component],
        component + "_version": arm["version"],
        quantity: rounds,
        "seed": seed,
    }
    if any(
        type(row[key]) is not type(value) or row[key] != value
        for key, value in expected.items()
    ):
        raise ValueError("allocator identity or workload differs from frozen arm")
    if row.get("free_mode", "local") != free_mode:
        raise ValueError("allocator free mode differs from frozen workload")
    if len(row["thread_placement"]) != len(cpus) or len(row["workers"]) != len(cpus):
        raise ValueError("allocator worker count does not match frozen arm")
    for worker, cpu in enumerate(cpus):
        observed = row["thread_placement"][worker]
        if (
            observed["initial_cpu"] != cpu
            or observed["final_cpu"] != cpu
            or observed["affinity_verified"] != 1
            or observed["observed_migrations"] != 0
            or observed["samples"] < 2
        ):
            raise ValueError("allocator worker affinity did not verify")
        reference = {
            "scheduler": expected_tasks,
            "allocator": expected_work,
            "vector": expected_vector,
        }[component]
        receipt = row["workers"][worker]
        if component == "vector":
            lanes = receipt["lanes"]
            if (
                type(lanes) is not int
                or lanes not in (1, 2, 4, 8, 16, 32, 64)
                or (arm["vector"] == "sched-flow" and lanes != 8)
            ):
                raise ValueError("unexpected affine vector lane count")
            receipt = {key: value for key, value in receipt.items() if key != "lanes"}
        owner = (worker - 1) % len(cpus) if free_mode == "ring" else worker
        if receipt != reference(owner, rounds, seed):
            raise ValueError("allocator work or payload witness did not verify")
    if "library" in arm:
        pin = arm["library"]
        if bind(Path(row["loaded_library"]), pin["sha256"]) != bind(
            Path(pin["path"]), pin["sha256"]
        ):
            raise ValueError("loaded reference allocator differs from pinned library")
    elif "loaded_library" in row:
        raise ValueError("unexpected external library in reference arm")
    if type(row["wall_ns"]) is not int or row["wall_ns"] <= 0:
        raise ValueError("missing allocator completion time")
    if component == "allocator" and (
        type(row.get("process_cpu_ns")) is not int
        or row["process_cpu_ns"] <= 0
        or type(row.get("peak_rss_kb")) is not int
        or row["peak_rss_kb"] <= 0
        or type(row.get("resident_kb")) is not int
        or row["resident_kb"] <= 0
        or row.get("latency_sample_interval") != 1024
        or type(row.get("latency_sample_count")) is not int
        or row["latency_sample_count"] <= 0
        or type(row.get("allocation_p99_ns")) is not int
        or type(row.get("deallocation_p99_ns")) is not int
    ):
        raise ValueError("allocator receipt lacks CPU, memory, or p99 measurements")
    operations = rounds * {"scheduler": 1, "allocator": 32, "vector": 4096}[component]
    return Fraction(len(cpus) * operations, row["wall_ns"])


def capture(args, design, arm, seed, stem, report):
    binary = bind(Path(arm["path"]), arm["sha256"])
    if "library" in arm:
        bind(Path(arm["library"]["path"]), arm["library"]["sha256"])
    cpus = design["cpus"]
    argv = [
        str(binary),
        str(design["rounds"]),
        str(seed),
        str(len(cpus)),
        ",".join(map(str, cpus)),
    ]
    if design["free_mode"] == "ring":
        argv.append("ring")
    stdout, stderr = (args.out / (stem + suffix) for suffix in (".json", ".stderr"))
    entry = {"capture": stdout.name, "stderr": stderr.name, "argv": argv}
    report["captures"].append(entry)
    if stable_environment() != report["environment"]:
        raise ValueError("environment changed before allocator reference capture")
    code = launch(argv, stdout, stderr, 15)
    entry.update(exit_code=code, capture_sha256=file_digest(stdout))
    if code == 77:
        raise Unsupported(
            stderr.read_text() or f"{stem} does not support requested workload"
        )
    if code:
        raise ValueError(f"{stem} exited {code}")
    if stable_environment() != report["environment"]:
        raise ValueError("environment changed during allocator reference capture")
    bind(binary, arm["sha256"])
    result = verify(
        decode_json(stdout.read_bytes()),
        arm,
        cpus,
        design["rounds"],
        seed,
        design["free_mode"],
    )
    entry["operations_per_ns"] = str(result)
    return result


def setup(raw, hardware):
    config = decode_json(raw)
    if config["schema_version"] != 1 or len(config["arms"]) != 2:
        raise ValueError("allocator design must declare exactly two arms")
    baseline, candidate = config["arms"]
    component = config.get("component", "allocator")
    allowed = {
        "allocator": ("jemalloc", "tcmalloc"),
        "scheduler": ("onetbb",),
        "vector": ("highway",),
    }
    if (
        component not in allowed
        or baseline[component] != "sched-flow"
        or baseline["version"] != "installed-package"
        or "library" in baseline
        or candidate[component] not in allowed[component]
        or not candidate["version"]
        or "library" not in candidate
    ):
        raise ValueError("design does not pin the baseline and a supported reference")
    rounds, workers, seed, repetitions = (
        config[key] for key in ("rounds", "workers", "seed", "repetitions")
    )
    free_mode = config.get("free_mode", "local")
    max_rounds = 2_000_000 if component == "allocator" else 10_000
    if (
        any(type(value) is not int for value in (rounds, workers, seed, repetitions))
        or not 1 <= rounds <= max_rounds
        or not 1 <= workers <= 8
        or not 1 <= seed <= 10**9 - repetitions
        or not 6 <= repetitions <= 32
        or repetitions % 2
    ):
        raise ValueError("invalid bounded allocator workload")
    if free_mode not in ("local", "ring") or (
        free_mode == "ring" and (component != "allocator" or workers < 2)
    ):
        raise ValueError("invalid allocator free mode")
    cpus, _, placement = effective_placement(hardware)
    if len(cpus) < workers:
        raise ValueError("allocator comparison would oversubscribe permitted CPUs")
    return config | {
        "cpus": cpus[:workers],
        "placement": placement,
        "free_mode": free_mode,
        "primary_metric": {
            "allocator": "allocation-deallocation-pairs-per-ns",
            "scheduler": "task-completions-per-ns",
            "vector": "transformed-elements-per-ns",
        }[component],
        "threshold": str(GUARDRAILS["throughput"][1]),
        "qualification_seed": seed,
        "evaluation_seeds": list(range(seed + 1, seed + repetitions + 1)),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("design", type=Path)
    parser.add_argument("--design-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument(
        "--mode", choices=("qualification", "measurement"), required=True
    )
    args = parser.parse_args()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": args.mode,
        "captures": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            raw = read_pinned(args.design, args.design_sha256)
            hardware = discover()
            frozen = setup(raw, hardware)
            write_json(args.out / "frozen.json", frozen)
            write_json(args.out / "hardware.json", hardware)
            report.update(
                environment=stable_environment(),
                design_sha256=digest(raw),
                frozen_sha256=file_digest(args.out / "frozen.json"),
                hardware_sha256=file_digest(args.out / "hardware.json"),
            )
            for role, arm in enumerate(frozen["arms"]):
                capture(
                    args,
                    frozen,
                    arm,
                    frozen["qualification_seed"],
                    f"qualification-{role}",
                    report,
                )
            if args.mode == "measurement":
                pairs = []
                for idx, seed in enumerate(frozen["evaluation_seeds"]):
                    order = (0, 1) if idx % 2 == 0 else (1, 0)
                    receipts = {
                        role: capture(
                            args,
                            frozen,
                            frozen["arms"][role],
                            seed,
                            f"pair-{idx:02d}-{role}",
                            report,
                        )
                        for role in order
                    }
                    pairs.append((receipts[0], receipts[1]))
                metric = compare_metric("throughput", pairs)
                report["statistical_evaluation"] = {
                    "status": metric["status"].upper(),
                    "throughput": metric,
                }
            report["status"] = "PASS"
    except Unsupported as error:
        report.update(status="UNSUPPORTED", reason=str(error))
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
        write_json(args.out / "evidence.json", report, default=float)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
