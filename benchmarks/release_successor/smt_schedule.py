"""Bounded scalar SMT schedule projection and audited row reconciliation.

This describes scheduled work, not the complete effective-input projection
needed to establish independence or qualification of whole arms.
"""

import smt_block

MAX_OFFERS = 1_000_000
NS = 1_000_000_000


def project(controls, *, mixed=False):
    """Project the deterministic open-loop offer schedule, excluding input values.

    This is limited to scalar-integer fixed-policy runs. Seed changes scalar
    input values, but does not change this schedule or its class counts. It
    must not be used alone as a complete effective-work independence key.
    """
    if type(controls) is not dict or set(controls) != smt_block.FIELDS:
        raise ValueError("invalid controls")
    if (
        controls["scope"] != smt_block.SCOPE
        or type(mixed) is not bool
        or controls["workload"] != ("mixed" if mixed else "scalar-integer")
        or controls["policy"] not in ("fixed1", "fixed2")
    ):
        raise ValueError("unsupported scalar schedule")
    rate, warmup, measurement, percent = (
        controls[k]
        for k in (
            "offered_per_core_per_second",
            "warmup_ns",
            "measurement_ns",
            "ves_percent",
        )
    )
    if (
        any(type(x) is not int for x in (rate, warmup, measurement, percent))
        or not 0 < rate <= 100_000
        or warmup < 0
        or warmup > 10 * NS
        or not 0 < measurement <= 120 * NS
        or percent not in (0, 25, 50, 75, 100)
    ):
        raise ValueError("invalid schedule geometry")
    count, remainder = divmod((warmup + measurement) * rate, NS)
    if remainder or not 0 < count <= MAX_OFFERS:
        raise ValueError("invalid schedule extent")
    cores = controls["cores"]
    if (
        type(cores) is not list
        or len(cores) not in (1, 2, 4, 7, 8)
        or any(
            type(p) is not dict
            or set(p) != {"primary", "peer", "auxiliary_cpu"}
            or any(type(v) is not int or v < 0 for v in p.values())
            for p in cores
        )
        or len({p["primary"] for p in cores}) != len(cores)
    ):
        raise ValueError("invalid placements")
    return {
        "format": (
            "successor-smt-mixed-schedule-v1"
            if mixed
            else "successor-smt-scalar-schedule-v1"
        ),
        "rate": rate,
        "warmup_ns": warmup,
        "measurement_ns": measurement,
        "ves_percent": percent,
        "cores": [dict(p) for p in cores],
        "offers_per_core": count,
    }


def bind(block):
    """Reconcile a direct verified_block result with its scheduled rows/counts."""
    try:
        if type(block) is not dict or block.get("format") != "successor-smt-block-v1":
            raise ValueError("verified SMT block required")
        schedule = project(
            block["controls"], mixed=block["controls"]["workload"] == "mixed"
        )
        rows = block["offers"]
        count = schedule["offers_per_core"]
        cores = schedule["cores"]
        if type(rows) is not list or len(rows) != count * len(cores):
            raise ValueError("offer coverage mismatch")
        reports = block["audit"]["cores"]
        if type(reports) is not list or len(reports) != len(cores):
            raise ValueError("audit coverage mismatch")
        origin = rows[0]["scheduled_ns"]
        if type(origin) is not int:
            raise ValueError("invalid origin")
        summaries = []
        for i, placement in enumerate(cores):
            totals = {"warmup": {"ts": 0, "ves": 0}, "measurement": {"ts": 0, "ves": 0}}
            for index in range(count):
                row = rows[i * count + index]
                offset = index * NS // schedule["rate"]
                cls = (
                    "ves"
                    if ((index % 100) * schedule["ves_percent"]) % 100
                    + schedule["ves_percent"]
                    >= 100
                    else "ts"
                )
                if (
                    type(row) is not dict
                    or row.get("type") not in ("task", "offer_drop")
                    or type(row.get("core")) is not int
                    or row["core"] != placement["primary"]
                    or type(row.get("offer")) is not int
                    or row["offer"] != index + 1
                    or type(row.get("scheduled_ns")) is not int
                    or row["scheduled_ns"] != origin + offset
                    or row.get("class") != cls
                ):
                    raise ValueError("ordered offer differs from schedule")
                window = "warmup" if offset < schedule["warmup_ns"] else "measurement"
                totals[window][cls] += 1
            report = reports[i]
            if (
                report["primary"] != placement["primary"]
                or report["scheduled_offers"] != count
            ):
                raise ValueError("audit core mismatch")
            for window in totals:
                for cls in ("ts", "ves"):
                    observed = (
                        report["classes"].get(cls, {}).get(window + "_offers", {})
                    )
                    if (
                        type(observed) is not dict
                        or any(type(v) is not int or v < 0 for v in observed.values())
                        or sum(observed.values()) != totals[window][cls]
                    ):
                        raise ValueError("audited class count mismatch")
            summaries.append({"primary": placement["primary"], "counts": totals})
        return {"schedule": schedule, "cores": summaries}
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed verified SMT block") from error
