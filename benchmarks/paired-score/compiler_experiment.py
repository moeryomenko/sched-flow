"""Train an isolated Clang PGO build and measure held-out lifecycle pairs."""

import argparse
from fractions import Fraction
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "cpu-workloads"))
from lifecycle_pair import validate_batch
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

TRAIN = (
    ("managed-ts", "scalar-recurrence", 2048, 24, 101),
    ("managed-ves", "scalar-recurrence", 2048, 24, 131),
    ("affine-ves", "affine-f32", 2048, 8192, 197),
)
BINARY = "driver/sched-flow-lifecycle"
PATHS = {
    "managed-ts": "scalar-recurrence",
    "dependency-chain": "scalar-recurrence",
    "affine-ves": "affine-f32",
}


def artifact(manifest_path, pin, variant=None, *, target=BINARY):
    raw = read_pinned(manifest_path, pin)
    row = decode_json(raw)
    if row["schema_version"] != 1 or row["status"] != "PASS":
        raise ValueError("unqualified compiler artifact")
    if variant and row["variant"] != variant:
        raise ValueError("unexpected compiler artifact variant")
    binary = bind(manifest_path.parent / target, row["artifacts"][target])
    return row, binary


def capture(
    args,
    output,
    binary,
    path,
    workload,
    count,
    steps,
    seed,
    prefix,
    report,
    *,
    env=None,
):
    stdout, stderr = (output / (prefix + suffix) for suffix in (".json", ".stderr"))
    argv = [str(binary), path, str(count), str(steps), "--seed", str(seed)]
    row = {"argv": argv, "stdout": stdout.name, "stderr": stderr.name}
    report["captures"].append(row)
    if stable_environment() != report["environment"]:
        raise ValueError("compiler experiment environment changed before workload")
    result = launch(argv, stdout, stderr, 20, env=env)
    row.update(exit_code=result, stdout_sha256=file_digest(stdout))
    if result:
        raise ValueError(f"{prefix} exited {result}")
    if stable_environment() != report["environment"]:
        raise ValueError("compiler experiment environment changed during workload")
    completed = decode_json(stdout.read_bytes())
    validate_batch(completed, path, {"workload": workload, "count": count}, steps, seed)
    if (
        completed["logical_cpu"] != args.cpu
        or completed["final_logical_cpu"] != args.cpu
    ):
        raise ValueError("compiler workload migrated outside fixture CPU")
    row["measurements"] = completed
    return completed


def train(args, report):
    manifest, binary = artifact(args.manifest, args.manifest_sha256, "pgo-instrument")
    profiler = shutil.which("llvm-profdata")
    if not profiler:
        report.update(status="UNSUPPORTED", reason="llvm-profdata-unavailable")
        return
    version = subprocess.check_output([profiler, "--version"], text=True, timeout=10)
    report.update(
        instrument_manifest_sha256=args.manifest_sha256,
        source_sha256=manifest["source_sha256"],
        training_design=TRAIN,
        toolchain=manifest["toolchain"],
        llvm_profdata={
            "path": profiler,
            "version": version,
            "sha256": file_digest(Path(profiler)),
        },
    )
    env = os.environ | {"LLVM_PROFILE_FILE": str(args.out / "train-%m-%p.profraw")}
    for idx, (path, workload, count, steps, seed) in enumerate(TRAIN):
        capture(
            args,
            args.out,
            binary,
            path,
            workload,
            count,
            steps,
            seed,
            f"training-{idx}",
            report,
            env=env,
        )
    artifact(args.manifest, args.manifest_sha256, "pgo-instrument")
    profiles = sorted(args.out.glob("train-*.profraw"))
    if not profiles or any(not item.stat().st_size for item in profiles):
        raise ValueError("instrumented runs did not create valid raw profiles")
    merged = args.out / "training.profdata"
    argv = [profiler, "merge", "-o", str(merged), *map(str, profiles)]
    code = launch(argv, args.out / "merge.stdout", args.out / "merge.stderr", 30)
    if code or not merged.stat().st_size:
        raise ValueError("profile merge failed")
    report.update(
        status="PASS",
        profile_merge_command=argv,
        merged_profile={"path": str(merged), "sha256": file_digest(merged)},
        raw_profiles={file.name: file_digest(file) for file in profiles},
    )


def verify_pair(rows):
    if rows[0]["checksum"] != rows[1]["checksum"]:
        raise ValueError("compiler variants produced different useful-work checksums")


def check_training(training, baseline, candidate, held_out):
    if (
        training["status"] != "PASS"
        or training["source_sha256"] != baseline["source_sha256"]
        or training["toolchain"] != baseline["toolchain"]
        or training["merged_profile"]["sha256"] != candidate["merged_profile"]["sha256"]
        or {seed for *_, seed in training["training_design"]} & set(held_out)
    ):
        raise ValueError("PGO profile provenance or held-out cohort did not verify")


def check_build_pair(baseline, candidate):
    if candidate["variant"] not in ("thinlto", "full-lto", "pgo-use"):
        raise ValueError("candidate must be a non-instrumented compiler variant")
    for key in ("source_sha256", "git_commit", "toolchain", "linker_flags", "liburing"):
        if baseline[key] != candidate[key]:
            raise ValueError(f"compiler artifacts differ in {key}")


def measure(args, report):
    baseline, left = artifact(args.baseline, args.baseline_sha256, "baseline")
    candidate, right = artifact(args.candidate, args.candidate_sha256)
    check_build_pair(baseline, candidate)
    workload = PATHS[args.path]
    seeds = list(range(701, 701 + args.repetitions))
    if candidate["variant"] == "pgo-use":
        if not args.training or not args.training_sha256:
            raise ValueError("PGO evaluation needs its pinned training receipt")
        training = decode_json(read_pinned(args.training, args.training_sha256))
        check_training(training, baseline, candidate, (503, *seeds))
    config = {
        "path": args.path,
        "count": args.count,
        "steps": args.steps,
        "qualification_seed": 503,
        "evaluation_seeds": seeds,
        "baseline_sha256": args.baseline_sha256,
        "candidate_sha256": args.candidate_sha256,
        "training_sha256": args.training_sha256,
        "thresholds": {
            name: str(GUARDRAILS[name][1])
            for name in ("throughput", "cpu_seconds_per_on_time")
        },
    }
    write_json(args.out / "frozen.json", config)
    report.update(
        frozen_sha256=file_digest(args.out / "frozen.json"),
        candidate_variant=candidate["variant"],
    )
    arms = (left, right)

    def pair(seed, order, stem):
        rows = {
            role: capture(
                args,
                args.out,
                arms[role],
                args.path,
                workload,
                args.count,
                args.steps,
                seed,
                f"{stem}-{role}",
                report,
            )
            for role in order
        }
        pair_rows = (rows[0], rows[1])
        verify_pair(pair_rows)
        return pair_rows

    pair(503, (0, 1), "qualification")
    rows = [
        pair(seed, (0, 1) if i % 2 == 0 else (1, 0), f"pair-{i:02d}")
        for i, seed in enumerate(seeds)
    ]
    metrics = {
        "throughput": compare_metric(
            "throughput",
            [
                tuple(
                    Fraction(row["completed_operations"], row["wall_ns"])
                    for row in same
                )
                for same in rows
            ],
        ),
        "cpu_seconds_per_on_time": compare_metric(
            "cpu_seconds_per_on_time",
            [
                tuple(
                    Fraction(row["process_cpu_ns"], row["completed_operations"])
                    for row in same
                )
                for same in rows
            ],
        ),
    }
    statuses = {row["status"] for row in metrics.values()}
    report["statistical_evaluation"] = {
        "status": (
            "FAIL"
            if "fail" in statuses
            else "PASS" if statuses == {"pass"} else "INCONCLUSIVE"
        ),
        "comparisons": metrics,
    }
    artifact(args.baseline, args.baseline_sha256, "baseline")
    artifact(args.candidate, args.candidate_sha256)
    report["status"] = "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="action", required=True)
    training = modes.add_parser("train")
    training.add_argument("manifest", type=Path)
    training.add_argument("--manifest-sha256", required=True)
    evaluation = modes.add_parser("measure")
    for side in ("baseline", "candidate", "training"):
        evaluation.add_argument(f"--{side}", type=Path, required=side != "training")
        evaluation.add_argument(f"--{side}-sha256", required=side != "training")
    evaluation.add_argument("--path", choices=PATHS, required=True)
    evaluation.add_argument("--count", type=int, default=2048)
    evaluation.add_argument("--steps", type=int, default=32)
    evaluation.add_argument(
        "--repetitions", type=int, default=8, choices=range(6, 33, 2)
    )
    for mode in (training, evaluation):
        mode.add_argument("--cpu", type=int)
        mode.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "diagnostic" if args.action == "train" else "measurement",
        "captures": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    original = os.sched_getaffinity(0)
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            args.cpu = min(original) if args.cpu is None else args.cpu
            if args.cpu not in original:
                raise ValueError("requested CPU outside effective mask")
            os.sched_setaffinity(0, {args.cpu})
            report.update(cpu=args.cpu, environment=stable_environment())
            (train if args.action == "train" else measure)(args, report)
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
        os.sched_setaffinity(0, original)
        write_json(args.out / "evidence.json", report, default=float)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
