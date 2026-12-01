"""Replay a local offer trace with one CPU worker and a fixed FIFO policy."""

import argparse
import hashlib
import json
import os
import platform
import random
import resource
import sys
import threading
import time
from array import array
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from load import (
    CHASE_STEPS,
    CHASE_WORDS,
    SCAN_BUFFER_BYTES,
    SCAN_BYTES,
    generate,
)

WAITING_CAPACITY = 32
SECOND_NS = 1_000_000_000


def chase(cycle, index):
    """Traverse dependent indices; a later load needs the earlier result."""
    for _ in range(CHASE_STEPS):
        index = cycle[index]
    return index


def replay(trace, scan_buffer, cycle):
    """Capture per-offer timestamps using a fixed monotonic observation window."""
    ready = threading.Condition()
    waiting = deque()
    events = []
    checksum = 0
    window = trace["window_ns"]

    def produce(origin):
        for offer in trace["offers"]:
            remaining = origin + offer["offer_ns"] - time.monotonic_ns()
            if remaining > 0:
                time.sleep(remaining / SECOND_NS)
            with ready:
                submitted_at = time.monotonic_ns() - origin
                if submitted_at >= window:
                    return
                event = {"id": offer["id"], "submit_ns": submitted_at}
                if len(waiting) >= WAITING_CAPACITY:
                    event["reject_ns"] = submitted_at
                else:
                    waiting.append((offer, event))
                    ready.notify()
                events.append(event)

    with ThreadPoolExecutor(max_workers=1) as producer:
        measure_cpu_from = time.process_time_ns()
        usage_before = resource.getrusage(resource.RUSAGE_SELF)
        origin = time.monotonic_ns()
        finished_producing = producer.submit(produce, origin)
        while True:
            with ready:
                now = time.monotonic_ns() - origin
                if now >= window:
                    break
                if not waiting:
                    ready.wait((window - now) / SECOND_NS)
                    continue
                offer, event = waiting.popleft()
                if now >= offer["deadline_ns"]:
                    event["expire_ns"] = now
                    continue
                event["start_ns"] = now

            index = offer["start_index"]
            if offer["kind"] == "scan":
                checksum ^= sum(scan_buffer[index : index + SCAN_BYTES])
            else:
                checksum ^= chase(cycle, index)
            event["finish_ns"] = time.monotonic_ns() - origin
        finished_producing.result()

    measured_cpu = time.process_time_ns() - measure_cpu_from
    usage_after = resource.getrusage(resource.RUSAGE_SELF)
    resources = {
        "pre_serialization_cpu_ns": measured_cpu,
        "peak_process_rss_bytes": usage_after.ru_maxrss * 1024,  # Linux units
        "resident_payload_capacity_bytes": len(scan_buffer)
        + len(cycle) * cycle.itemsize,
        "measurement_minor_faults": usage_after.ru_minflt - usage_before.ru_minflt,
        "measurement_major_faults": usage_after.ru_majflt - usage_before.ru_majflt,
    }
    return {
        "events": events,
        "resources": resources,
        "lost_records": 0,
        "checksum": checksum,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    args = parser.parse_args()
    if sys.platform != "linux":
        parser.error("the local calibration uses Linux resource accounting")

    trace_bytes = args.trace.read_bytes()
    trace = json.loads(trace_bytes)
    if trace["repeat"] not in range(3) or trace != generate(
        trace["split"], trace["repeat"]
    ):
        parser.error("expected a trace from load.py")
    scan_buffer = bytes(range(256)) * (SCAN_BUFFER_BYTES // 256)
    order = list(range(CHASE_WORDS))
    random.Random(trace["seed"]).shuffle(order)
    cycle = array("I", [0]) * CHASE_WORDS
    for index in range(CHASE_WORDS - 1):
        cycle[order[index]] = order[index + 1]
    cycle[order[-1]] = order[0]
    del order
    for index in range(32):
        sum(scan_buffer[index : index + SCAN_BYTES])
        chase(cycle, index)

    run = replay(trace, scan_buffer, cycle)
    run["trace_sha256"] = hashlib.sha256(trace_bytes).hexdigest()
    run["host"] = {
        "kernel": platform.release(),
        "machine": platform.machine(),
        "python": sys.version,
        "gil_enabled": getattr(sys, "_is_gil_enabled", lambda: True)(),
        "switch_interval_s": sys.getswitchinterval(),
        "allowed_cpus": sorted(os.sched_getaffinity(0)),
        "scheduler": os.sched_getscheduler(0),
    }
    print(json.dumps(run, separators=(",", ":")))


if __name__ == "__main__":
    main()
