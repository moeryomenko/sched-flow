"""Pinned, externally asserted SMT eligibility and observed overlap diagnostic.

Pins authenticate assertion bytes only. They do not prove scheduler eligibility,
continuous CPU residency, independent custody, or release qualification.
"""

import copy
import hashlib
import json
import re

import smt_block
import smt_overlap
import smt_payload

MAX_SIDECAR_BYTES = 65536
MAX_WINDOWS = 16
MAX_INTERVALS = 4096
MAX_WINDOW_OFFERS = 2_000_000


def inspect(
    raw,
    capture_sha256,
    controls,
    approved_policies,
    sidecar,
    sidecar_sha256,
    *,
    context,
    windows,
    max_sidecar_bytes,
):
    """Audit one pinned capture and bounded assertions for caller-selected windows.

    ``context`` independently identifies phase/cell/slot/arm/ordinal. ``windows``
    is an independently supplied ordered list of half-open absolute intervals.
    Missing or explicit unknown class assertions make that window unavailable;
    an explicit empty interval list means known empty for this assertion only.
    """
    if (
        type(max_sidecar_bytes) is not int
        or not 0 < max_sidecar_bytes <= MAX_SIDECAR_BYTES
        or type(context) is not dict
        or set(context) != {"phase", "cell", "slot", "arm", "ordinal"}
        or context["phase"] not in ("calibration", "held-out")
        or type(context["cell"]) is not list
        or len(context["cell"]) != 3
        or context["cell"][0] != "saturated-smt"
        or any(type(x) is not str or not x or len(x) > 128 for x in context["cell"])
        or type(context["slot"]) is not str
        or not context["slot"]
        or len(context["slot"]) > 128
        or context["arm"] not in ("fixed", "candidate")
        or type(context["ordinal"]) is not int
        or context["ordinal"] < 0
        or type(windows) is not list
        or not 0 < len(windows) <= MAX_WINDOWS
    ):
        raise ValueError("invalid SMT sidecar scope or bounds")
    if (
        type(controls) is not dict
        or set(controls) != smt_block.FIELDS
        or type(controls["cores"]) is not list
        or len(controls["cores"]) not in (1, 2, 4, 7, 8)
        or any(
            type(core) is not dict
            or set(core) != {"primary", "peer", "auxiliary_cpu"}
            or any(type(value) is not int for value in core.values())
            for core in controls["cores"]
        )
        or any(
            type(controls[key]) is not int
            for key in smt_block.FIELDS
            - {"scope", "policy", "workload", "coordinator_shared", "cores"}
        )
        or any(
            type(controls[key]) is not str or len(controls[key]) > 128
            for key in ("scope", "policy", "workload")
        )
        or type(controls["coordinator_shared"]) is not bool
        or type(approved_policies) not in (tuple, list, set, frozenset)
        or not 0 < len(approved_policies) <= 2
        or any(
            type(value) is not str or value not in ("fixed1", "fixed2")
            for value in approved_policies
        )
    ):
        raise ValueError("invalid bounded SMT controls")
    previous = -1
    for window in windows:
        if (
            type(window) is not list
            or len(window) != 2
            or any(type(x) is not int for x in window)
            or window[0] < previous
            or window[0] >= window[1]
        ):
            raise ValueError("invalid ordered SMT windows")
        previous = window[1]
    context, windows, controls, approved_policies = copy.deepcopy(
        (context, windows, controls, approved_policies)
    )
    if sidecar is None:
        if sidecar_sha256 is not None:
            raise ValueError("sidecar pin without assertion")
    elif (
        type(sidecar) is not bytes
        or not 0 < len(sidecar) <= max_sidecar_bytes
        or type(sidecar_sha256) is not str
        or re.fullmatch(r"[0-9a-f]{64}", sidecar_sha256) is None
        or hashlib.sha256(sidecar).hexdigest() != sidecar_sha256
    ):
        raise ValueError("invalid SMT sidecar pin or size")
    block = smt_block.verified_block(raw, capture_sha256, controls, approved_policies)
    payload = smt_payload.verify(block)
    start, end = block["measurement_window_ns"]
    if any(not start <= low < high <= end for low, high in windows):
        raise ValueError("SMT window outside measurement phase")
    if len(block["offers"]) * len(windows) > MAX_WINDOW_OFFERS:
        raise ValueError("SMT overlap work bound exceeded")
    result = dict(
        format="successor-smt-overlap-sidecar-diagnostic-v1",
        capture_sha256=capture_sha256,
        sidecar_sha256=sidecar_sha256,
        context=context,
        payload_checked=payload["checked"],
        windows=[],
    )
    if sidecar is None:
        result["windows"] = [
            dict(start_ns=low, end_ns=high, status="unavailable", cores=None)
            for low, high in windows
        ]
        return result
    try:
        assertion = json.loads(
            sidecar,
            object_pairs_hook=smt_block.unique_object,
            parse_constant=lambda _: (_ for _ in ()).throw(
                ValueError("nonfinite JSON")
            ),
        )
        if (
            type(assertion) is not dict
            or set(assertion) != {"format", "capture_sha256", "context", "windows"}
            or assertion["format"] != "successor-smt-eligibility-assertion-v1"
            or assertion["capture_sha256"] != capture_sha256
            or json.dumps(assertion["context"], sort_keys=True)
            != json.dumps(context, sort_keys=True)
            or type(assertion["windows"]) is not list
            or len(assertion["windows"]) != len(windows)
        ):
            raise ValueError("SMT sidecar identity mismatch")
        placements = {p["primary"]: p["peer"] for p in controls["cores"]}
        span_count = 0
        for record, (low, high) in zip(assertion["windows"], windows, strict=True):
            if (
                type(record) is not dict
                or set(record) != {"start_ns", "end_ns", "eligibility"}
                or type(record["start_ns"]) is not int
                or record["start_ns"] != low
                or type(record["end_ns"]) is not int
                or record["end_ns"] != high
                or type(record["eligibility"]) is not list
                or len(record["eligibility"]) > 2 * len(placements)
            ):
                raise ValueError("invalid SMT sidecar window")
            eligibility = {}
            for entry in record["eligibility"]:
                if (
                    type(entry) is not dict
                    or set(entry) != {"primary", "peer", "class", "intervals"}
                    or type(entry["primary"]) is not int
                    or entry["primary"] not in placements
                    or type(entry["peer"]) is not int
                    or entry["peer"] != placements[entry["primary"]]
                    or entry["class"] not in ("ts", "ves")
                ):
                    raise ValueError("invalid SMT eligibility identity")
                key = (entry["primary"], entry["class"])
                if key in eligibility:
                    raise ValueError("duplicate SMT eligibility identity")
                spans = entry["intervals"]
                if spans is not None:
                    if type(spans) is not list:
                        raise ValueError("invalid SMT eligibility intervals")
                    previous_end = low
                    for span in spans:
                        if (
                            type(span) is not list
                            or len(span) != 2
                            or any(type(x) is not int for x in span)
                            or not previous_end <= span[0] < span[1] <= high
                        ):
                            raise ValueError("invalid SMT eligibility chronology")
                        previous_end = span[1]
                        span_count += 1
                        if span_count > MAX_INTERVALS:
                            raise ValueError("SMT eligibility interval bound exceeded")
                eligibility[key] = spans
            complete = len(eligibility) == 2 * len(placements) and all(
                v is not None for v in eligibility.values()
            )
            if complete:
                report = smt_overlap.measured_overlap(block, low, high, eligibility)
                cores = [
                    dict(
                        primary=core["primary"],
                        peer=core["peer"],
                        overlap_ns=core["overlap_ns"],
                    )
                    for core in report["cores"]
                ]
            else:
                cores = None
            result["windows"].append(
                dict(
                    start_ns=low,
                    end_ns=high,
                    status="assertion-complete" if complete else "unavailable",
                    cores=cores,
                )
            )
        return result
    except (
        KeyError,
        TypeError,
        IndexError,
        UnicodeError,
        json.JSONDecodeError,
        RecursionError,
    ) as error:
        raise ValueError("malformed SMT sidecar") from error
