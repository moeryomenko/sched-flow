"""Join pinned SMT payload endpoints to independently attested switch closure.

The caller authenticates all pins, task lifetimes, permitted CPUs and the
common-namespace binding independently. A hash identifies assertions; it does
not authenticate a recorder, custody, namespace or actual hardware execution.
Scheduler-current intervals do not account for interrupts or eligibility.
"""

import bisect
import copy
import hashlib
import json
import re

import smt_switch_closure
import smt_payload
import smt_thread_link

MAX_BINDING_BYTES = 65536


def _pairs(pairs):
    value = {}
    for key, item in pairs:
        if key in value:
            raise ValueError("duplicate residency binding member")
        value[key] = item
    return value


def _nonfinite(_):
    raise ValueError("nonfinite residency binding value")


def inspect(
    producer,
    producer_sha256,
    controls,
    mixed,
    approved_policies,
    switch,
    switch_sha256,
    binding,
    binding_sha256,
    *,
    scope,
    run_id,
    boot_id,
    pid_namespace,
    time_namespace,
    contrast,
    tasks,
    cpus,
    max_payloads,
    max_switch_bytes,
    max_switch_records,
    max_binding_bytes
):
    """Verify one common-namespace scope and intersect half-open task intervals.

    ``binding`` is a separately pinned externally authenticated assertion that
    these exact sources, scope, task lifetimes, CPUs and namespace identities
    belong together. The caller must authenticate that assertion and the
    recorder's unfiltered loss-free coverage; this function cannot do either.
    No mapped namespace mode is accepted. Partial residency remains incomplete.
    """
    if (
        type(binding) is not bytes
        or type(binding_sha256) is not str
        or re.fullmatch(r"[0-9a-f]{64}", binding_sha256) is None
        or type(max_binding_bytes) is not int
        or not 0 < max_binding_bytes <= MAX_BINDING_BYTES
        or not 0 < len(binding) <= max_binding_bytes
        or hashlib.sha256(binding).hexdigest() != binding_sha256
        or type(scope) is not dict
        or set(scope) != {"phase", "cell", "slot", "arm", "ordinal"}
        or scope["phase"] not in ("calibration", "held-out")
        or type(scope["cell"]) is not list
        or len(scope["cell"]) != 3
        or scope["cell"][0] != "saturated-smt"
        or any(type(x) is not str or not x or len(x) > 128 for x in scope["cell"])
        or type(scope["slot"]) is not str
        or not scope["slot"]
        or len(scope["slot"]) > 128
        or scope["arm"] not in ("fixed", "candidate")
        or type(scope["ordinal"]) is not int
        or scope["ordinal"] < 0
        or any(
            type(value) is not str or not value or len(value) > 256
            for value in (run_id, boot_id, pid_namespace, time_namespace)
        )
        or type(approved_policies) not in (tuple, list, set, frozenset)
        or not 0 < len(approved_policies) <= 2
        or any(
            type(value) is not str or value not in ("fixed1", "fixed2")
            for value in approved_policies
        )
        or type(contrast) is not dict
        or set(contrast) != {"fixed", "candidate"}
        or any(type(value) is not str for value in contrast.values())
        or set(contrast.values()) != {"fixed1", "fixed2"}
        or type(tasks) is not dict
        or not 0 < len(tasks) <= smt_switch_closure.MAX_TASKS
        or type(cpus) is not list
        or not 0 < len(cpus) <= smt_switch_closure.MAX_CPUS
    ):
        raise ValueError("invalid independent residency binding or bounds")
    # Bound container shapes before copying caller-owned identities.
    for tid, task in tasks.items():
        if (
            type(tid) is not int
            or type(task) is not dict
            or set(task) != {"pid", "start_ns", "end_ns"}
            or any(type(task[k]) is not int for k in task)
        ):
            raise ValueError("invalid bounded task identities")
    if any(type(cpu) is not int for cpu in cpus):
        raise ValueError("invalid bounded CPU identities")
    smt_payload.project_mixed(controls, mixed)
    scope, tasks, cpus, controls, mixed, approved_policies, contrast = copy.deepcopy(
        (scope, tasks, cpus, controls, mixed, approved_policies, contrast)
    )
    if controls["policy"] != contrast[scope["arm"]]:
        raise ValueError("residency arm policy mismatch")
    try:
        asserted = json.loads(
            binding, object_pairs_hook=_pairs, parse_constant=_nonfinite
        )
        producer_link = smt_thread_link.inspect(
            producer,
            producer_sha256,
            controls,
            mixed,
            approved_policies,
            max_tasks=max_payloads,
        )
        start, end = (
            producer_link["measurement_start_ns"],
            producer_link["measurement_end_ns"],
        )
        expected = dict(
            format="smt-residency-binding-v1",
            scope=scope,
            producer_sha256=producer_sha256,
            switch_sha256=switch_sha256,
            run_id=run_id,
            boot_id=boot_id,
            pid_namespace=pid_namespace,
            time_namespace=time_namespace,
            contrast=contrast,
            namespace_relation="common",
            clock="CLOCK_MONOTONIC",
            start_ns=start,
            end_ns=end,
            cpus=cpus,
            tasks=[dict(tid=tid, **tasks[tid]) for tid in sorted(tasks)],
        )
        if json.dumps(asserted, sort_keys=True, separators=(",", ":")) != json.dumps(
            expected, sort_keys=True, separators=(",", ":")
        ):
            raise ValueError("residency binding mismatch")
        placements = {p["primary"]: p["peer"] for p in controls["cores"]}
        allowed = [cpu for pair in placements.items() for cpu in pair]
        if (
            len(allowed) != len(set(allowed))
            or cpus != sorted(allowed)
            or set(tasks) != {item["tid"] for item in producer_link["tasks"]}
            or any(
                tasks[item["tid"]]["pid"] != item["pid"]
                for item in producer_link["tasks"]
            )
            or any(
                not tasks[item["tid"]]["start_ns"]
                < item["start_ns"]
                < item["end_ns"]
                < tasks[item["tid"]]["end_ns"]
                for item in producer_link["tasks"]
            )
            or any(
                item["core"] not in placements
                or item["cpu"] not in (item["core"], placements[item["core"]])
                for item in producer_link["tasks"]
            )
        ):
            raise ValueError("residency task or permitted CPU mismatch")
        closure = smt_switch_closure.inspect(
            switch,
            switch_sha256,
            run_id=run_id,
            boot_id=boot_id,
            tasks=tasks,
            cpus=cpus,
            start_ns=start,
            end_ns=end,
            max_bytes=max_switch_bytes,
            max_records=max_switch_records,
        )
        by_tid = {row["tid"]: row["intervals"] for row in closure["tasks"]}
        starts = {tid: [span[1] for span in spans] for tid, spans in by_tid.items()}
        selected = []
        for item in producer_link["tasks"]:
            low, high = max(start, item["start_ns"]), min(end, item["end_ns"])
            if low < high:
                selected.append((low, high, item))
        # One thread cannot have overlapping payloads. Distinct threads may
        # overlap in wall time when one is preempted on the same CPU; the
        # switch closure independently accounts for exclusive current time.
        for key in ("tid",):
            previous = {}
            for low, high, item in sorted(
                selected, key=lambda item: (item[2][key], item[0], item[1])
            ):
                if low < previous.get(item[key], -1):
                    raise ValueError("overlapping SMT payload placement")
                previous[item[key]] = high
        results = []
        for low, high, item in selected:
            spans = by_tid[item["tid"]]
            index = max(0, bisect.bisect_right(starts[item["tid"]], low) - 1)
            current = 0
            while index < len(spans) and spans[index][1] < high:
                cpu, begin, finish = spans[index]
                overlap = max(0, min(high, finish) - max(low, begin))
                if overlap and cpu != item["cpu"]:
                    raise ValueError("SMT payload observed on unexpected CPU")
                current += overlap
                index += 1
            results.append(
                dict(
                    core=item["core"],
                    offer=item["offer"],
                    generation=item["generation"],
                    pid=item["pid"],
                    tid=item["tid"],
                    cpu=item["cpu"],
                    start_ns=low,
                    end_ns=high,
                    scheduler_current_ns=current,
                    complete=current == high - low,
                )
            )
        return dict(
            format="smt-payload-residency-join-v1",
            scope=scope,
            run_id=run_id,
            boot_id=boot_id,
            producer_sha256=producer_sha256,
            switch_sha256=switch_sha256,
            binding_sha256=binding_sha256,
            namespace=dict(pid=pid_namespace, time=time_namespace, assertion="common"),
            clock="CLOCK_MONOTONIC",
            start_ns=start,
            end_ns=end,
            status=(
                "unavailable"
                if not results
                else "complete" if all(x["complete"] for x in results) else "incomplete"
            ),
            tasks=results,
        )
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
        RecursionError,
    ) as error:
        raise ValueError("malformed residency join inputs") from error
