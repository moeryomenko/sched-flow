#!/usr/bin/env python3
"""Convert one open-loop JSON-lines trace to a paired-analysis arm."""
import argparse
import json
import math
import re
import sys

import paired


def convert(records, metadata, revision, binary_sha256):
    if not isinstance(records, list) or not records:
        raise ValueError("empty trace")
    summary = records[0]
    timed = "warmup_ms" in summary or "measurement_ms" in summary
    fields = (
        "type",
        "mode",
        "workers",
        "offers",
        "period_us",
        "drain_timeout_ms",
        "timed_out",
    )
    paired._object(
        summary, fields + (("warmup_ms", "measurement_ms") if timed else ()), "summary"
    )
    if summary["type"] != "summary" or summary["mode"] not in ("system", "fixed"):
        raise ValueError("invalid trace summary")
    if summary["timed_out"] is not False:
        raise ValueError("timed-out or invalid trace")
    for key, low, high in (
        ("workers", 1, 32),
        ("offers", 2, 10000),
        ("period_us", 1, 100000),
        ("drain_timeout_ms", 1, 10000),
    ):
        if type(summary[key]) is not int or not low <= summary[key] <= high:
            raise ValueError(f"invalid {key}")
    count, period = summary["offers"], summary["period_us"] * 1000
    if len(records) != count + 1:
        raise ValueError("incomplete trace")
    if timed:
        warmup, measurement = summary["warmup_ms"], summary["measurement_ms"]
        if (
            type(warmup) is not int
            or type(measurement) is not int
            or not 0 <= warmup <= 10000
            or not 1 <= measurement <= 30000
        ):
            raise ValueError("invalid phase duration")
        start, end = warmup * 1_000_000, (warmup + measurement) * 1_000_000
        if (
            not (count - 1) * period < end <= count * period
            or start > (count - 1) * period
        ):
            raise ValueError("offer count does not cover phase duration")
    else:
        if (count - 1) * summary["period_us"] > 10000000:
            raise ValueError("invalid duration")
        start, end = 0, count * period
    if (
        not isinstance(metadata, dict)
        or not metadata
        or not paired._finite_tree(metadata)
    ):
        raise ValueError("metadata must be a nonempty finite JSON object")
    for value, length in ((revision, 40), (binary_sha256, 64)):
        if not isinstance(value, str) or not re.fullmatch(
            r"[0-9a-f]{%d}" % length, value
        ):
            raise ValueError("invalid revision or binary hash")
    latencies = []
    seen = set()
    rejects = {name: 0 for name in ("busy", "full", "stopped")}
    on_time = 0
    for offer in records[1:]:
        paired._object(
            offer,
            (
                "type",
                "index",
                "scheduler",
                "scheduled_ns",
                "attempt_ns",
                "completion_ns",
                "outcome",
            ),
            "offer",
        )
        index = offer["index"]
        if type(index) is not int or not 0 <= index < count or index in seen:
            raise ValueError("invalid or duplicate offer index")
        seen.add(index)
        if offer["type"] != "offer" or offer["scheduler"] != (
            "ts" if index % 2 == 0 else "ves"
        ):
            raise ValueError("invalid offer type or scheduler")
        scheduled, attempt, completion = (
            offer[k] for k in ("scheduled_ns", "attempt_ns", "completion_ns")
        )
        if (
            any(type(x) is not int for x in (scheduled, attempt, completion))
            or scheduled != index * period
            or not scheduled <= attempt <= completion
        ):
            raise ValueError("invalid offer timestamps")
        outcome = offer["outcome"]
        if outcome not in ("value", "busy", "full", "stopped"):
            raise ValueError("unknown, pending, or error outcome")
        if scheduled < start:
            continue
        if outcome == "value":
            latencies.append(completion - scheduled)
            on_time += completion < end
        elif isinstance(outcome, str) and outcome in rejects:
            rejects[outcome] += 1
        else:
            raise ValueError("unknown, pending, or error outcome")
    if not latencies:
        raise ValueError("no completed offers for latency percentiles")
    latencies.sort()
    trace_config = {
        k: summary[k] for k in ("workers", "offers", "period_us", "drain_timeout_ms")
    }
    if timed:
        trace_config.update(warmup_ms=warmup, measurement_ms=measurement)
    measured = sum(1 for i in range(count) if i * period >= start)
    configuration = {
        "trace": trace_config,
        "metadata": metadata,
        "latency_quantile": "nearest-rank",
        "throughput": "on-time-completions-per-offer-window",
    }
    arm = {
        "configuration": configuration,
        "provenance": {"revision": revision, "binary_sha256": binary_sha256},
        "offered": measured,
        "completed": len(latencies),
        "rejected": sum(rejects.values()),
        "throughput_per_second": on_time * 1_000_000_000 / (end - start),
        "p99_ns": latencies[math.ceil(99 * len(latencies) / 100) - 1],
        "p999_ns": latencies[math.ceil(999 * len(latencies) / 1000) - 1],
    }
    return {
        "mode": summary["mode"],
        "arm": arm,
        "diagnostics": {
            "warmup_offered": count - measured,
            "on_time_completed": on_time,
            "late_completed": len(latencies) - on_time,
            "rejections": rejects,
        },
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument(
        "--metadata", required=True, help="JSON file describing run configuration"
    )
    parser.add_argument("--revision", required=True)
    parser.add_argument("--binary-sha256", required=True)
    args = parser.parse_args()
    try:
        with open(args.metadata, encoding="utf-8") as source:
            metadata = json.load(source, object_pairs_hook=paired._unique_object)
        with open(args.trace, encoding="utf-8") as source:
            records = [
                json.loads(line, object_pairs_hook=paired._unique_object)
                for line in source
            ]
        print(
            json.dumps(
                convert(records, metadata, args.revision, args.binary_sha256),
                indent=2,
                allow_nan=False,
            )
        )
    except (OSError, ValueError, OverflowError, TypeError) as error:
        print(f"import_trace: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
