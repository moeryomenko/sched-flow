"""Successor v1 geometry and effective-input checks, without capture authority.

The caller authenticates the complete plan and independently authorized limits
before calling. The adapter-owned projection must validate every effective
control and ordered offer and return JSON data containing only executed work;
labels, seeds and timestamps alone are not effective variation. This module
neither supplies such an adapter nor opens inputs, dispatches, validates custody,
or proves observed population floors. The caller must bind its result and the
ordered plan to signed request and receipt, then independently audit both arms.
"""

import hashlib
import json


_LIMITS = (
    "blocks",
    "offers",
    "duration_ns",
    "file_bytes",
    "record_bytes",
    "memory_bytes",
    "scratch_bytes",
)
_GEOMETRY = (
    "blocks",
    "offers_per_block",
    "warmup_ns",
    "measurement_ns",
    "drain_ns",
    "quiescence_ns",
    "placement",
    "file_bytes",
    "record_bytes",
    "memory_bytes",
    "scratch_bytes",
)


def _positive(value):
    return type(value) is int and value > 0


def _digest(value):
    try:
        data = json.dumps(
            value,
            sort_keys=True,
            separators=(",", ":"),
            ensure_ascii=True,
            allow_nan=False,
        ).encode("ascii")
    except (TypeError, ValueError, UnicodeError) as error:
        raise ValueError("invalid effective projection") from error
    return hashlib.sha256(data).hexdigest()


def validate_plan(plan, limits, project):
    """Validate one committed plan and return ordered per-slot block digests.

    Limits are independent, per-arm bounds for the entire cell, except memory
    and scratch which are peak bounds. Byte estimates must be conservative and
    must later be enforced by the dispatcher and audited independently.
    project(plan, block) is trusted adapter code, not a plan-supplied
    digest or label. It must reject contradictory controls and preserve all
    effective geometry and offers in its projection.
    """
    try:
        if (
            not isinstance(plan, dict)
            or set(plan) != {"version", "phase", "cell", "geometry", "slots"}
            or type(plan["version"]) is not int
            or plan["version"] != 1
            or plan["phase"] not in ("calibration", "held-out")
        ):
            raise ValueError("invalid successor plan")
        cell = plan["cell"]
        if (
            not isinstance(cell, list)
            or len(cell) != 3
            or any(not isinstance(x, str) or not x for x in cell)
        ):
            raise ValueError("invalid cell identity")
        if (
            not isinstance(limits, dict)
            or set(limits) != set(_LIMITS)
            or any(not _positive(limits[k]) for k in _LIMITS)
        ):
            raise ValueError("invalid independent limits")
        g = plan["geometry"]
        if not isinstance(g, dict) or set(g) != set(_GEOMETRY):
            raise ValueError("invalid geometry fields")
        if any(
            not _positive(g[k])
            for k in _GEOMETRY
            if k not in ("offers_per_block", "placement")
        ):
            raise ValueError("invalid geometry bound")
        offers = g["offers_per_block"]
        if (
            not isinstance(offers, dict)
            or not offers
            or any(
                not isinstance(k, str) or not k or not _positive(v)
                for k, v in offers.items()
            )
        ):
            raise ValueError("invalid class offers")
        placement = g["placement"]
        if (
            not isinstance(placement, list)
            or not placement
            or any(type(x) is not int or x < 0 for x in placement)
            or len(set(placement)) != len(placement)
        ):
            raise ValueError("invalid placement")
        slots = plan["slots"]
        count = 6 if plan["phase"] == "calibration" else 18
        if not isinstance(slots, list) or len(slots) != count:
            raise ValueError("invalid slot count")
        bounds = {
            "blocks": count * g["blocks"],
            "offers": count * g["blocks"] * sum(offers.values()),
            "duration_ns": count
            * g["blocks"]
            * sum(
                g[k]
                for k in ("warmup_ns", "measurement_ns", "drain_ns", "quiescence_ns")
            ),
            "file_bytes": count * g["blocks"] * g["file_bytes"],
            "record_bytes": count * g["blocks"] * g["record_bytes"],
            "memory_bytes": g["memory_bytes"],
            "scratch_bytes": g["scratch_bytes"],
        }
        if any(bounds[k] > limits[k] for k in _LIMITS):
            raise ValueError("geometry exceeds independent limits")
        result, ids, seen = [], set(), set()
        for coordinate, slot in enumerate(slots):
            if (
                not isinstance(slot, dict)
                or set(slot) != {"id", "coordinate", "order", "blocks"}
                or not isinstance(slot["id"], str)
                or not slot["id"]
                or slot["id"] in ids
                or type(slot["coordinate"]) is not int
                or slot["coordinate"] != coordinate
                or slot["order"]
                != ("fixed-first" if coordinate % 2 == 0 else "candidate-first")
                or not isinstance(slot["blocks"], list)
                or len(slot["blocks"]) != g["blocks"]
            ):
                raise ValueError("invalid slot identity, order or blocks")
            ids.add(slot["id"])
            digests = []
            for block in slot["blocks"]:
                digest = _digest(project(plan, block))
                if digest in seen:
                    raise ValueError("reused effective block")
                digests.append(digest)
            seen.update(digests)
            result.append(tuple(digests))
        return tuple(result)
    except (KeyError, TypeError) as error:
        raise ValueError("malformed successor plan") from error


def validate_population_capacity(plan, requirements):
    """Reject geometry that cannot reach the verifier-derived floors in one arm.

    Call after validating the exact plan and deriving applicable requirements.
    Scheduled offers only bound potential observations. Raw replay still has
    to prove every required population separately for each captured arm.
    """
    if not isinstance(requirements, list) or not requirements:
        raise ValueError("missing applicable population requirements")
    try:
        geometry = plan["geometry"]
        blocks = geometry["blocks"]
        offers = geometry["offers_per_block"]
        if not _positive(blocks) or not isinstance(offers, dict):
            raise ValueError("invalid population geometry")
        keys = set()
        for rule in requirements:
            scope, population, metric, floor = (
                rule[key] for key in ("scope", "population", "metric", "minimum_count")
            )
            if (
                not isinstance(population, str)
                or not population
                or not isinstance(metric, str)
                or not metric
                or type(floor) is not int
                or floor < 0
            ):
                raise ValueError("invalid applicable population requirement")
            identity = (scope, population, metric)
            if identity in keys:
                raise ValueError("duplicate applicable population requirement")
            keys.add(identity)
            if scope == "class":
                offered = offers.get(population)
                if not _positive(offered):
                    raise ValueError(f"unplanned class population: {population}")
                upper = blocks * offered
            elif (scope, population) in (
                ("lifecycle-v1", "@lifecycle"),
                ("run", "@run"),
            ):
                # One lifecycle duration or run resource observation per block.
                upper = blocks
            else:
                raise ValueError("unknown applicable population scope")
            if upper < floor:
                raise ValueError(
                    f"population cannot reach floor: {scope}/{population}/{metric}"
                )
    except (KeyError, TypeError) as error:
        raise ValueError(
            "invalid applicable population requirement or geometry"
        ) from error


def validate_matrix(plans, limits, project):
    """Reject effective block reuse across independently authenticated plans."""
    if not isinstance(plans, list) or not plans:
        raise ValueError("empty matrix")
    seen, identities, result = set(), set(), []
    for plan in plans:
        bound = validate_plan(plan, limits, project)
        identity = (plan["phase"], *plan["cell"])
        if identity in identities:
            raise ValueError("duplicate phase and cell")
        identities.add(identity)
        for slot in bound:
            if seen.intersection(slot):
                raise ValueError("reused effective block across plans")
            seen.update(slot)
        result.append(bound)
    return tuple(result)
