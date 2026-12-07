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
    "throughput": ("throughput", "cutoff-completions", "measurement-duration", 0),
    "goodput": ("goodput", "on-time-completions", "measurement-duration", 0),
    "p99": ("p99", "offer-to-completion", "exact-samples", 10_000),
    "p99-99": ("p99.99", "offer-to-completion", "exact-samples", 1_000_000),
    "p99-999": ("p99.999", "offer-to-completion", "exact-samples", 10_000_000),
    "lifecycle-p99": ("@lifecycle/p99", "shutdown-to-quiescence", "complete-lifecycles", 10_000),
    "cpu-seconds-per-on-time": ("cpu_seconds_per_on_time", "boundary-cpu", "on-time-completions", 1),
    "peak-retained-bytes": ("peak_retained_bytes", "boundary-retention", "contributing-blocks", 1),
    "incremental-peak-rss-bytes": ("incremental_peak_rss_bytes", "boundary-incremental-rss", "contributing-blocks", 1),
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
        if fixture == "cancel" and population in ("idle", "queued", "committed") and metric in ("p99", "p99-99", "p99-999"):
            source = "stop-to-payload-return"
        entries.append(dict(metric=metric, frozen_key=frozen, scope=scope,
                            population=population, source=source,
                            denominator=denominator, minimum_count=floor))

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
        if (not isinstance(observed, dict) or set(observed) != {"requirement", "count", "exact", "complete"}
                or observed["requirement"] != entry or observed["exact"] is not True
                or observed["complete"] is not True or type(observed["count"]) is not int
                or observed["count"] < entry["minimum_count"]):
            reasons.append(f"unavailable observation: {entry['scope']}/{entry['population']}/{entry['metric']}")
    return reasons
