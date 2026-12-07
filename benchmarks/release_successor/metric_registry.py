"""Verifier-owned metric requirements; this module does not audit captures.

Inputs must be independently authenticated and the plan validated by the frozen
scorer. Observation checks consume independently audited evidence, never score
summaries. No currently available native adapter supplies all these audits.
"""

VERSION = "release-metric-registry-v1"
# source and denominator identify the exact population, not a telemetry claim.
SPECS = {
    "rejection": ("rejection", "offer-dispositions", "in-window-offers", 1),
    "deadline-failure": ("deadline_failure", "deadline-dispositions", "due-offers", 1),
    "unfinished": ("unfinished", "cutoff-state", "in-window-offers", 1),
    "oldest-age-ns": ("oldest_age_ns", "cutoff-state", "in-window-offers", 1),
    "throughput": ("throughput", "cutoff-completions", "measurement-duration", 1),
    "goodput": ("goodput", "on-time-completions", "measurement-duration", 0),
    "p99": ("p99", "offer-to-completion", "exact-samples", 10_000),
    "p99-99": ("p99.99", "offer-to-completion", "exact-samples", 1_000_000),
    "p99-999": ("p99.999", "offer-to-completion", "exact-samples", 10_000_000),
    "lifecycle-p99": (
        "@lifecycle/p99",
        "shutdown-to-quiescence",
        "complete-lifecycles",
        10_000,
    ),
    "cpu-seconds-per-on-time": (
        "cpu_seconds_per_on_time",
        "boundary-cpu",
        "on-time-completions",
        0,
    ),
    "peak-retained-bytes": (
        "peak_retained_bytes",
        "boundary-retention",
        "contributing-blocks",
        1,
    ),
    "incremental-peak-rss-bytes": (
        "incremental_peak_rss_bytes",
        "boundary-incremental-rss",
        "contributing-blocks",
        1,
    ),
}


def derive(scorer, plan):
    """Return canonical entries from a validated, independently bound native plan."""
    scorer.validate_plan(plan)
    if plan["adapter"] != "native-blocks":
        raise ValueError("registry requires a native plan")
    fixture = plan["primary"][0]["arm_descriptor"]["geometry"]["fixture"]
    classes = plan["classes"]
    entries = []

    def add(metric, scope, population):
        frozen, source, denominator, floor = SPECS[metric]
        if (
            fixture == "cancel"
            and population in ("idle", "queued", "committed")
            and metric in ("p99", "p99-99", "p99-999")
        ):
            source = "stop-to-payload-return"
        entries.append(
            dict(
                metric=metric,
                frozen_key=frozen,
                scope=scope,
                population=population,
                source=source,
                denominator=denominator,
                minimum_count=floor,
            )
        )

    by_frozen = {spec[0]: metric for metric, spec in SPECS.items()}
    for population in classes:
        metrics = scorer.GUARDRAILS if len(classes) > 1 else scorer.CLASS_METRICS
        for frozen in metrics:
            if scorer.applicable(fixture, population, frozen):
                metric = by_frozen[frozen]
                add(metric, "class", population)
                if frozen == "p99":
                    add("p99-99", "class", population)
                    add("p99-999", "class", population)
    for frozen in scorer.COSTS:
        if scorer.applicable(fixture, "@run", frozen):
            add(by_frozen[frozen], "run", "@run")
    if fixture == "shutdown" and scorer.applicable(fixture, "@lifecycle", "p99"):
        add("lifecycle-p99", "lifecycle-v1", "@lifecycle")
    return sorted(entries, key=lambda x: (x["scope"], x["population"], x["metric"]))


def validate_observations(entries, observations):
    """Check independently audited completeness, identity and count per entry.

    This structural gate cannot establish that the caller's audit is genuine;
    it intentionally does not interpret summaries as exact native observations.
    """
    if not isinstance(observations, list) or len(observations) != len(entries):
        return ["observation coverage mismatch"]
    reasons = []
    for entry, observed in zip(entries, observations, strict=True):
        if (
            not isinstance(observed, dict)
            or set(observed) != {"requirement", "count", "exact", "complete"}
            or observed["requirement"] != entry
            or observed["exact"] is not True
            or observed["complete"] is not True
            or type(observed["count"]) is not int
            or observed["count"] < entry["minimum_count"]
        ):
            reasons.append(
                f"unavailable observation: {entry['scope']}/{entry['population']}/{entry['metric']}"
            )
    return reasons


def normalize_native_observations(entries, arm, block_count):
    """Extract supported counts from an independently replayed native arm.

    This is not a capture parser or an authenticity check. The trusted caller
    must bind the arm to the frozen native replay and block count, and pass the
    exact derived registry entries. Unknown or
    unsupported fields stay unavailable, including sampled resource peaks.
    """
    if type(block_count) is not int or block_count <= 0 or not isinstance(arm, dict):
        raise ValueError("invalid audited arm or block count")
    audit = arm.get("audit", {})
    populations = audit.get("classes", {}) if isinstance(audit, dict) else {}
    complete = (
        arm.get("matched") is True
        and isinstance(populations, dict)
        and audit.get("uncaptured_offers") == 0
        and "unknown/work" not in populations
    )
    results = []
    for entry in entries:
        count = None
        scope, name, metric = entry["scope"], entry["population"], entry["metric"]
        population = populations.get(name, {}) if scope == "class" else {}
        if not isinstance(population, dict):
            population = {}
        if complete and metric in (
            "rejection",
            "deadline-failure",
            "unfinished",
            "oldest-age-ns",
            "goodput",
        ):
            status = arm.get("metric_observations", {})
            status = status.get(name, {}) if isinstance(status, dict) else {}
            frozen = entry["frozen_key"]

            def natural(field):
                value = population.get(field)
                return type(value) is int and value >= 0

            offered = population.get("offered")
            if (
                isinstance(status, dict)
                and status.get(frozen) == "observed"
                and natural("offered")
                and offered > 0
            ):
                if (
                    metric == "rejection"
                    and natural("rejected")
                    and population["rejected"] <= offered
                ):
                    count = offered
                elif (
                    metric == "deadline-failure"
                    and natural("due")
                    and population["due"] > 0
                    and population["due"] <= offered
                    and natural("deadline_failures")
                    and population["deadline_failures"] <= population["due"]
                    and population.get("offers_without_deadline") == 0
                ):
                    count = population["due"]
                elif (
                    metric in ("unfinished", "oldest-age-ns")
                    and natural("unfinished")
                    and population["unfinished"] <= offered
                    and population.get("cutoff_admission_unknown") == 0
                ):
                    oldest = population.get("oldest_accepted_unfinished_ns")
                    if (population["unfinished"] == 0 and oldest is None) or (
                        population["unfinished"] > 0
                        and type(oldest) is int
                        and oldest >= 0
                    ):
                        count = offered
                elif (
                    metric == "goodput"
                    and natural("on_time")
                    and natural("completed")
                    and population["on_time"] <= population["completed"] <= offered
                    and population.get("offers_without_deadline") == 0
                    and type(audit.get("duration_ns")) is int
                    and audit["duration_ns"] > 0
                ):
                    count = population["on_time"]
        elif complete and metric in ("p99", "p99-99", "p99-999"):
            timing = population.get("exact_timing", {})
            key = (
                "stop_to_payload_return_ns"
                if entry["source"] == "stop-to-payload-return"
                else "offer_to_completion_ns"
            )
            if (
                isinstance(timing, dict)
                and population.get("score_tail_population") == key
            ):
                report = timing.get(key, {})
                if isinstance(report, dict):
                    count = report.get("n")
        elif complete and metric == "lifecycle-p99":
            lifecycle = arm.get("lifecycle", {})
            if isinstance(lifecycle, dict):
                report = lifecycle.get("shutdown_to_quiescence_ns", {})
                if isinstance(report, dict):
                    count = report.get("n")
        elif complete and metric == "peak-retained-bytes":
            counts = arm.get("resource_observation_blocks", {})
            resources = arm.get("resources", {})
            blocks = counts.get(name, {}) if isinstance(counts, dict) else {}
            resource = resources.get(name, {}) if isinstance(resources, dict) else {}
            if (
                isinstance(blocks, dict)
                and type(blocks.get("peak_retained_bytes")) is int
                and blocks["peak_retained_bytes"] == block_count
                and isinstance(resource, dict)
                and type(resource.get("peak_retained_bytes")) is int
                and resource["peak_retained_bytes"] >= 0
            ):
                count = block_count
        elif complete and metric == "cpu-seconds-per-on-time":
            counts = arm.get("resource_observation_blocks", {})
            resources = arm.get("resources", {})
            blocks = counts.get(name, {}) if isinstance(counts, dict) else {}
            resource = resources.get(name, {}) if isinstance(resources, dict) else {}
            if (
                isinstance(blocks, dict)
                and blocks.get("cpu_ns") == block_count
                and isinstance(resource, dict)
                and type(resource.get("cpu_ns")) is int
                and resource["cpu_ns"] >= 0
            ):
                relevant = populations.values() if scope == "run" else [population]
                relevant = list(relevant)
                if (
                    (
                        scope == "run"
                        or (
                            type(population.get("offered")) is int
                            and population["offered"] > 0
                        )
                    )
                    and relevant
                    and all(
                        isinstance(p, dict)
                        and p.get("offers_without_deadline") == 0
                        and type(p.get("on_time")) is int
                        and p["on_time"] >= 0
                        for p in relevant
                    )
                ):
                    count = sum(p["on_time"] for p in relevant)
        elif complete and metric == "throughput":
            count = population.get("completed")
            if (
                type(population.get("offered")) is not int
                or population["offered"] <= 0
                or type(audit.get("duration_ns")) is not int
                or audit["duration_ns"] <= 0
            ):
                count = None
        valid = type(count) is int and count >= 0
        results.append(
            {
                "requirement": entry,
                "count": count if valid else 0,
                "exact": valid,
                "complete": valid,
            }
        )
    return results


def audit_cell_populations(scorer, plan, replay):
    """Audit selected native arm populations without promoting release status.

    The caller must supply a pinned validated plan and the direct frozen replay
    from independently authenticated captures. This function does not establish
    capture provenance, independence, quality, authority, or eligibility.
    """
    entries = derive(scorer, plan)
    if (
        not isinstance(replay, dict)
        or replay.get("format") != "paired-score-report-v1"
        or replay.get("adapter") != "native-blocks"
        or replay.get("case") != plan["case"]
        or replay.get("load") != plan["load"]
    ):
        raise ValueError("invalid frozen native replay")
    groups = []
    slots = {}
    for group in ("primary", "reserve"):
        rows, declared = replay.get(group), plan[group]
        if not isinstance(rows, list) or len(rows) != len(declared):
            raise ValueError("replay attempt coverage mismatch")
        for row, slot in zip(rows, declared, strict=True):
            if (
                not isinstance(row, dict)
                or row.get("id") != slot["id"]
                or row.get("order") != slot["order"]
                or slot["id"] in slots
                or not isinstance(row.get("arms"), dict)
            ):
                raise ValueError("replay attempt identity mismatch")
            slots[slot["id"]] = slot
        groups.append(rows)
    primary, reserve = groups
    selected = primary.copy()
    for extra in reserve:
        if extra.get("status") == "missing":
            continue
        eligible = [
            i
            for i, pair in enumerate(selected)
            if pair["order"] == extra["order"] and pair.get("replaceable")
        ]
        if eligible and extra.get("status") == "observed":
            selected[eligible[0]] = extra
    if replay.get("selected") != [pair["id"] for pair in selected]:
        raise ValueError("selected attempts differ from frozen selection")
    hard = []
    for pair in primary + reserve:
        for name, arm in pair["arms"].items():
            if isinstance(arm, dict) and arm.get("matched") is True:
                for reason in arm.get("hard_failures", []):
                    hard.append({"pair": pair["id"], "arm": name, "reason": reason})
    problems = []
    for pair in selected:
        if pair.get("status") != "observed":
            problems.append({"pair": pair["id"], "reason": "attempt not observed"})
            continue
        block_count = slots[pair["id"]]["arm_descriptor"]["geometry"]["blocks"]
        for name in ("fixed", "candidate"):
            arm = pair["arms"].get(name)
            if not isinstance(arm, dict) or arm.get("matched") is not True:
                problems.append(
                    {"pair": pair["id"], "arm": name, "reason": "arm unmatched"}
                )
                continue
            observations = normalize_native_observations(entries, arm, block_count)
            for reason in validate_observations(entries, observations):
                problems.append({"pair": pair["id"], "arm": name, "reason": reason})
    return {
        "status": "fail" if hard else "inconclusive",
        "hard_failures": hard,
        "population_complete": not problems,
        "problems": problems,
        "selected": [pair["id"] for pair in selected],
    }
