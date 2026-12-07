"""Conservative overlap from previously validated successor SMT records.

This is development evidence, not topology, custody, policy, or release
qualification. The caller must authenticate the measurement window, physical
sibling topology, and each eligible interval independently. A queued task is
counted only while its class is independently known eligible on that core.
Entry/exit CPU observations do not prove uninterrupted CPU residency; body
intervals are the native audit's observed bounds, not hardware tracing.
"""

from collections import Counter, defaultdict


def measured_overlap(block, start_ns, end_ns, eligible):
    """Intersect body, confirmed queue and eligibility half-open intervals.

    ``block`` must be the unmodified result of smt_block.verified_block; this
    function does not authenticate or re-audit it. ``eligible`` maps
    (primary_cpu, class) to independently validated half-open intervals; an
    absent key means eligibility is unknown and supplies no positive evidence.
    Caller must authenticate that the requested window lies within the block's
    measurement phase and that every interval applies to this exact block.
    Durations count each instant once per core; class combinations are exposed
    as non-overlapping segments. Queue intervals are conservative because
    acceptance can be observed after dispatch. No population floor is applied.
    """
    if (
        type(start_ns) is not int
        or type(end_ns) is not int
        or start_ns < 0
        or start_ns >= end_ns
        or type(eligible) is not dict
    ):
        raise ValueError("invalid measurement window or eligibility")
    if type(block) is not dict or block.get("format") != "successor-smt-block-v1":
        raise ValueError("validated successor SMT block required")
    window = block.get("measurement_window_ns")
    if (
        type(window) is not tuple
        or len(window) != 2
        or any(type(bound) is not int for bound in window)
        or not 0 <= window[0] <= start_ns < end_ns <= window[1]
    ):
        raise ValueError("window outside the audited SMT measurement phase")
    placements = block["controls"]["cores"]
    cores = {p["primary"]: p["peer"] for p in placements}
    events = {core: defaultdict(list) for core in cores}

    def add(core, key, low, high):
        low, high = max(low, start_ns), min(high, end_ns)
        if low < high:
            events[core][low].append((key, 1))
            events[core][high].append((key, -1))

    for key, spans in eligible.items():
        if (
            type(key) is not tuple
            or len(key) != 2
            or type(key[0]) is not int
            or key[0] not in cores
            or key[1] not in ("ts", "ves")
            or type(spans) not in (list, tuple)
        ):
            raise ValueError("invalid eligibility key or intervals")
        for span in spans:
            if (
                type(span) not in (list, tuple)
                or len(span) != 2
                or any(type(t) is not int for t in span)
                or span[0] < 0
                or span[0] >= span[1]
            ):
                raise ValueError("invalid eligibility interval")
            add(key[0], ("eligible", key[1]), *span)
    for offer in block["offers"]:
        if offer["type"] != "task":
            continue
        core, cls = offer["core"], offer["class"]
        cpu = offer["entry_cpu"]
        add(core, ("body", cpu, cls), offer["started_ns"], offer["ended_ns"])
        add(core, ("queue", cls), offer["accepted_ns"], offer["dispatched_ns"])

    reports = []
    for core, peer in cores.items():
        counts = Counter()
        intervals = []
        total = 0
        times = sorted(events[core])
        for index, timestamp in enumerate(times[:-1]):
            for key, delta in events[core][timestamp]:
                counts[key] += delta
            next_time = times[index + 1]
            primary = [cls for cls in ("ts", "ves") if counts[("body", core, cls)] > 0]
            other = [cls for cls in ("ts", "ves") if counts[("body", peer, cls)] > 0]
            queued = [
                cls
                for cls in ("ts", "ves")
                if counts[("queue", cls)] > 0 and counts[("eligible", cls)] > 0
            ]
            if primary and other and queued:
                # The native audit establishes at most one body per logical CPU.
                if len(primary) != 1 or len(other) != 1:
                    raise ValueError("conflicting body classes")
                total += next_time - timestamp
                segment = dict(
                    start_ns=timestamp,
                    end_ns=next_time,
                    primary_class=primary[0],
                    peer_class=other[0],
                    queued_classes=queued,
                )
                if (
                    intervals
                    and intervals[-1]["end_ns"] == timestamp
                    and all(
                        intervals[-1][k] == segment[k]
                        for k in ("primary_class", "peer_class", "queued_classes")
                    )
                ):
                    intervals[-1]["end_ns"] = next_time
                else:
                    intervals.append(segment)
        reports.append(
            dict(primary=core, peer=peer, overlap_ns=total, intervals=intervals)
        )
    return dict(
        format="successor-smt-overlap-v1",
        raw_sha256=block["raw_sha256"],
        start_ns=start_ns,
        end_ns=end_ns,
        cores=reports,
    )
