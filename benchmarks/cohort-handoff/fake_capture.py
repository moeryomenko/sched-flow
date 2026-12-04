"""Frozen score-plan validation and an in-process synthetic capture model."""

import sys
from collections import Counter
from decimal import Decimal
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "paired-score"))

from captures import decode_json, natural, require
from score import INVALID_CAPTURE_ERRORS, validate_plan
from whole_arm_descriptor import canonical_bytes, commitment, describe, effective_ledger
from whole_arms import MAX_RECORD_BYTES, block_seeds


class UnsupportedAdapter(ValueError):
    """The score plan is outside the fake runner's scope."""


def synthetic_plan(data):
    """Validate the same frozen plan the offline scorer will consume."""
    plan = decode_json(data)
    if not isinstance(plan, dict) or plan.get("adapter") != "synthetic-blocks":
        raise UnsupportedAdapter
    require(isinstance(plan["settings"], dict), "invalid synthetic controls")
    plan["absolute"] = decode_json(data, parse_float=Decimal)["absolute"]
    validate_plan(plan)
    return plan


def validate_ledgers(plan, ledgers):
    """Validate and commit to every block before claiming even the primary."""
    slots = plan["primary"] + plan["reserve"]
    require(
        ledgers.keys() == {slot["id"] for slot in slots}, "missing or extra ledgers"
    )
    effective_blocks = {}
    seen = set()
    for slot in slots:
        descriptor = slot["arm_descriptor"]
        design = descriptor["geometry"]
        blocks = ledgers[slot["id"]]
        require(isinstance(blocks, list), "ordered ledger list required")
        observed = describe(
            **{
                key: value
                for key, value in descriptor.items()
                if key
                not in ("format", "ledger_sequence_sha256", "effective_work_sha256")
            },
            ledgers=blocks,
        )
        require(
            commitment(observed) == slot["ledger_sha256"],
            "ordered ledger commitment mismatch",
        )
        seeds = block_seeds(descriptor["master"], descriptor["pair"], len(blocks))
        counts = Counter(dict.fromkeys(plan["classes"], 0))
        digests = []
        for ledger, seed in zip(blocks, seeds, strict=True):
            require(
                ledger["format"] == "paired-score-synthetic-ledger-v1"
                and natural(ledger["seed"], "seed") == seed
                and len(ledger["offers"]) == design["offers_per_block"],
                "invalid synthetic ledger identity",
            )
            previous = 0
            for index, offer in enumerate(ledger["offers"]):
                arrival = natural(offer["offer_ns"], "offer_ns")
                deadline = offer["deadline_ns"]
                require(
                    natural(offer["id"], "offer ID") == index
                    and offer["kind"] in counts
                    and previous <= arrival < design["cutoff_ns"]
                    and (deadline is None or natural(deadline, "deadline") > arrival),
                    "invalid scheduled offer",
                )
                counts[offer["kind"]] += 1
                previous = arrival
            digest = commitment(effective_ledger(ledger, "synthetic"))
            require(digest not in seen, "duplicate effective block")
            seen.add(digest)
            digests.append(digest)
        require(counts == plan["offers_per_class"], "whole-arm offer counts differ")
        effective_blocks[slot["id"]] = digests
    return effective_blocks


def capture(slot, ledgers, provenance, *, trace_loss):
    """Return original synthetic NDJSON. This backend performs no external I/O."""
    arm = provenance["arm"]
    descriptor = slot["arm_descriptor"]
    first = slot["order"].removesuffix("-first")
    second = "fixed" if first == "candidate" else "candidate"
    # A virtual clock orders the synthetic arms including unused gaps and reserves.
    clock = provenance["sequence"] * (len(ledgers) + 1)
    records = []
    for block, ledger in enumerate(ledgers):
        digest = commitment(ledger)
        count = len(ledger["offers"])
        loss = int(trace_loss and block == 0)
        events = [
            {
                "id": item["id"],
                "submit_ns": item["offer_ns"],
                "accept_ns": item["offer_ns"],
                "outcome": "success",
                "terminal_ns": item["offer_ns"],
                "retire_ns": item["offer_ns"],
            }
            for item in ledger["offers"]
        ]
        raw = {
            "format": "paired-score-synthetic-capture-v1",
            "trace_sha256": digest,
            "arm": descriptor["arms"][arm]["effective"],
            "settings": descriptor["controls"],
            "lost_records": loss,
            "drain_end_ns": descriptor["geometry"]["cutoff_ns"],
            "outstanding_after_drain": 0,
            "runtime_counts": {
                "offered": count,
                "accepted": count,
                "rejected": 0,
                "delivered": count,
                "retired": count,
            },
            "resources": {
                "cpu_ns": 1,
                "peak_retained_bytes": 0,
                "peak_charge_bytes": 0,
                "rss_baseline_bytes": 0,
                "rss_peak_bytes": 0,
            },
            "events": events,
        }
        line = canonical_bytes(
            {
                "fixture": "synthetic",
                "load": descriptor["load"],
                "pair": descriptor["pair"],
                "arm": arm,
                "order": [first, second],
                "block": block,
                "seed": ledger["seed"],
                "ledger": ledger,
                "ledger_sha256": digest,
                "started_monotonic_ns": clock + block,
                "finished_monotonic_ns": clock + block + 1,
                "status": "trace-loss" if loss else "captured",
                "raw": raw,
                "dispatch": provenance,
            }
        )
        require(
            len(line) < MAX_RECORD_BYTES, "fake capture exceeds scorer record bound"
        )
        records.append(line + b"\n")
    return b"".join(records)
