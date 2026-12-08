"""Qualify shaped CPU, FILE transformation and TCP streaming ledgers."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
from types import SimpleNamespace

from integrated_arrivals import PROFILES, accounting, reshape
from sample_design import cache_geometry

BENCHMARKS = Path(__file__).resolve().parents[1]
sys.path[:0] = [
    str(BENCHMARKS / name) for name in ("cpu-workloads", "io-workloads", "paired-score")
]
import cpu_workloads as cpu
import replay as io
from hardware import discover
from research import bind, file_digest, measurement_lock, stable_environment, write_json

WORKLOADS = (
    "mixed-cpu",
    "in-memory-analytics",
    "file-transform",
    "tcp-stream",
    "dag",
    "rpc",
    "vector-service",
    "mixed-service",
    "overloaded-service",
)


def create(args):
    common = {
        "seed": args.seed,
        "count": args.count,
        "spacing_ns": args.spacing_ns,
        "window_ns": args.window_ns,
        "deadline_ns": args.deadline_ns,
    }
    if args.workload in ("mixed-cpu", "in-memory-analytics"):
        geometry = {}
        if args.workload == "in-memory-analytics":
            placement = cpu.topology(args.cpu, None, None, False)
            llc = placement["llc"]["bytes"]
            elements = min(cpu.MAX_ELEMENTS, (llc + llc // 8) // 4)
            try:
                geometry = cache_geometry("mixed", "exceeds-llc", llc, elements)
            except ValueError as error:
                raise cpu.Unsupported(str(error)) from error
        ledger = cpu.generate(
            SimpleNamespace(
                **(
                    cpu.DEFAULTS
                    | common
                    | ({"table_elements": geometry["elements"]} if geometry else {})
                ),
                workload="mixed",
            )
        )
        shaped = reshape(ledger, args.profile, args.spacing_ns)
        cpu.validate_ledger(shaped)
    else:
        kind = {
            "file-transform": "file",
            "tcp-stream": "tcp",
            "dag": "file",
            "overloaded-service": "file",
            "rpc": "tcp",
            "vector-service": "tcp",
            "mixed-service": "tcp",
        }[args.workload]
        shaped = reshape(io.generate(kind, **common), args.profile, args.spacing_ns)
        io.validate_ledger(shaped)
        if args.workload in ("dag", "overloaded-service"):
            shaped.update(kind="dag", split="native-integrated-dag")
    if args.workload == "mixed-service":
        for offer in shaped["offers"]:
            offer["kind"] = "ves" if offer["id"] % 2 else "ts"
            if offer["kind"] == "ts":
                offer["deadline_ns"] = offer["offer_ns"] + max(1, args.deadline_ns // 4)
    return shaped


def replay(args, ledger, raw_ledger, binary):
    if args.workload in ("mixed-cpu", "in-memory-analytics"):
        config = SimpleNamespace(
            binary=binary,
            cpu=args.cpu,
            producer_cpu=None,
            sibling_cpu=None,
            load="none",
            admission="fixed",
            prefetch="demand",
            cache="warm",
            size=(
                "exceeds-llc" if args.workload == "in-memory-analytics" else "fits-llc"
            ),
            hold_after=None,
            pause_cpu_until_ns=0,
        )
        capture = cpu.replay(config, ledger)
        qualification = cpu.reconcile(ledger, capture)
        classes = accounting(
            ledger,
            capture["events"],
            completion_key="finish_ns",
            attempt_key="submit_ns",
            default_class=None,
        )
        if args.workload == "in-memory-analytics":
            qualification["working_set"] = {
                "input_bytes": cpu.input_bytes(ledger),
                "llc_bytes": capture["topology"]["llc"]["bytes"],
                "scope": "footprint-exceeds-discovered-llc",
            }
        return capture, qualification, classes
    if args.workload in ("dag", "overloaded-service"):
        placement = cpu.topology(args.cpu, None, None, False)
        overload = args.workload == "overloaded-service"
        argv = [str(binary), str(args.cpu), str(placement["producer_cpu"])]
        if overload:
            argv.append("overload")
        result = subprocess.run(
            argv,
            input=io.native_input(ledger | {"kind": "file", "split": "native-io-dev"}),
            text=True,
            capture_output=True,
            timeout=15,
        )
        if result.returncode == 77:
            raise cpu.Unsupported(result.stderr.strip())
        if result.returncode:
            raise ValueError(f"DAG native fixture: {result.stderr.strip()}")
        capture = io.read_json(result.stdout)
        if capture["workload"] != "dag" or capture["schema_version"] != 1:
            raise ValueError("unexpected DAG capture")
        for key, expected in (
            ("driver_placement", args.cpu),
            ("producer_placement", placement["producer_cpu"]),
        ):
            observed = capture[key]
            if (
                observed["initial_cpu"] != expected
                or observed["final_cpu"] != expected
                or observed["affinity_verified"] != 1
                or observed["observed_migrations"] != 0
                or observed["samples"] < 2
            ):
                raise ValueError("DAG placement receipt is invalid")
        proof = {"status": "PASS", "node_kinds": ["ts", "ts", "ves"]}
        canceled = rejected = 0
        attempts = []
        for event in capture["events"]:
            success = "finish_ns" in event
            stopped = "canceled_ns" in event
            denied = "rejected" in event
            attempt = event.get("attempt_ns")
            if (
                event["completed_nodes"] != (3 if success else 0)
                or sum((success, stopped, denied)) != int(attempt is not None)
                or (
                    denied
                    and event["rejected"] not in (cpu.CONTENDED, cpu.FRONTIER_EXHAUSTED)
                )
                or (
                    stopped
                    and (
                        not overload
                        or event["id"] % 4
                        or event["canceled_ns"] < attempt
                    )
                )
            ):
                raise ValueError("DAG node or disposition accounting mismatch")
            canceled += stopped
            rejected += denied
            if attempt is not None:
                attempts.append(attempt)
        if overload:
            reclaim = capture["reclaim"]
            if not (
                canceled > 0
                and rejected > 0
                and attempts
                and 0 < reclaim["reclaimed_pages"] <= reclaim["reused_pages"]
                and reclaim["reclaimed_pages"] <= reclaim["advised_pages"]
                and 0 < reclaim["page_bytes"]
                and 0 <= reclaim["start_ns"] < reclaim["finish_ns"]
                and min(attempts) <= reclaim["finish_ns"]
                and reclaim["start_ns"] <= max(attempts)
            ):
                raise ValueError(
                    "overload requires cancellation, rejected admission and observed reclaim during offers"
                )
            proof.update(canceled=canceled, rejected=rejected, reclaim=reclaim)
        elif "reclaim" in capture:
            raise ValueError("unexpected DAG reclaim behavior")
        classes = accounting(
            ledger,
            capture["events"],
            completion_key="finish_ns",
            attempt_key="attempt_ns",
            default_class="dag",
        )
        return capture, proof, classes
    stream = args.workload == "tcp-stream"
    rpc = args.workload == "rpc"
    vector = args.workload == "vector-service"
    mixed = args.workload == "mixed-service"
    capture = io.replay(
        raw_ledger,
        binary,
        "multishot" if stream or rpc or vector or mixed else "fixed",
        args.cpu,
        research_frame_bytes=(
            16384 if stream or vector or mixed else 64 if rpc else None
        ),
        rpc=rpc,
        vector_service=vector,
        mixed_service=mixed,
        receive_pause_ns=(
            (args.receive_pause_ns or 1) if vector or mixed else args.receive_pause_ns
        ),
    )
    if capture.get("status") == "UNSUPPORTED":
        raise cpu.Unsupported(capture["reason"])
    classes = accounting(
        ledger,
        capture["offers"],
        completion_key="response_ns" if rpc or vector or mixed else "delivery_ns",
        attempt_key="attempt_ns",
        default_class=args.workload if rpc or vector or mixed else ledger["kind"],
    )
    return capture, capture["summary"], classes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--binary-sha256", required=True)
    parser.add_argument("--workload", choices=WORKLOADS, required=True)
    parser.add_argument("--profile", choices=PROFILES, required=True)
    parser.add_argument("--receive-pause-ns", type=int)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--seed", type=int, default=29)
    parser.add_argument("--count", type=int, default=32)
    parser.add_argument("--spacing-ns", type=int, default=500_000)
    parser.add_argument("--window-ns", type=int, default=60_000_000)
    parser.add_argument("--deadline-ns", type=int, default=10_000_000)
    args = parser.parse_args()
    if args.receive_pause_ns is not None and (
        args.workload not in ("tcp-stream", "vector-service", "mixed-service")
        or not 0 < args.receive_pause_ns < args.window_ns
    ):
        parser.error("receive pause requires a TCP stream and must fit the window")
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "qualification",
        "workload": args.workload,
        "profile": args.profile,
        "receive_pause_ns": args.receive_pause_ns,
        "binary_sha256": args.binary_sha256,
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(Path("/tmp/sched-flow-performance.lock")):
            args.cpu = min(os.sched_getaffinity(0)) if args.cpu is None else args.cpu
            if args.cpu not in os.sched_getaffinity(0):
                raise ValueError("fixture CPU is outside the effective mask")
            binary = bind(args.binary, args.binary_sha256)
            ledger = create(args)
            write_json(args.out / "ledger.json", ledger)
            write_json(args.out / "hardware.json", discover())
            report.update(
                workload_ledger_digest=file_digest(args.out / "ledger.json"),
                hardware_sha256=file_digest(args.out / "hardware.json"),
                environment=stable_environment(),
            )
            capture, qualification, classes = replay(
                args, ledger, (args.out / "ledger.json").read_bytes(), binary
            )
            write_json(args.out / "capture.json", capture)
            bind(binary, args.binary_sha256)
            if stable_environment() != report["environment"]:
                raise ValueError("environment changed during integrated replay")
            overall = {
                key: sum(row[key] for row in classes.values())
                for key in (
                    "offered",
                    "attempted",
                    "completed_by_cutoff",
                    "completed_after_cutoff",
                    "deadline_met",
                    "deadline_missed",
                    "unattempted",
                )
            }
            report.update(
                capture_sha256=file_digest(args.out / "capture.json"),
                qualification=qualification,
                classes=classes,
                overall=overall,
            )
            if not all(row["completed_by_cutoff"] > 0 for row in classes.values()):
                raise ValueError(
                    "a workload class completed no useful operations by cutoff"
                )
            if (
                args.workload in ("mixed-cpu", "in-memory-analytics")
                and not qualification["capture_gate_pass"]
            ):
                raise ValueError(
                    "native CPU capture failed its development eligibility check"
                )
            report["status"] = "PASS"
    except cpu.Unsupported as error:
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
        write_json(args.out / "evidence.json", report)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
