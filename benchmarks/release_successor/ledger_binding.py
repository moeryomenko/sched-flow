"""Bind already authorized native ledger snapshots; never acquire sealed inputs.

The caller authenticates and validates the complete v1 plan first. Pre-capture
commitment-only readiness must not call this helper on sealed inputs. This is
not a dispatcher or evidence of authorization. The frozen ledgers CLI limits
pair coordinates to 0..15; this verifier does not change that CLI limitation.
"""

from types import SimpleNamespace


def bind_slot(slot, records, *, frozen):
    """Return ordered effective hashes for one independently validated slot.

    records are strictly parsed in-memory generator-v1 objects, already authorized
    for access. The caller supplies independently trusted frozen descriptor,
    native generator, design and adapter bindings as attributes of frozen.
    This helper opens no inputs and executes no workload. Multiplicity is
    retained. Reject duplicate JSON members and non-finite values when parsing.
    """
    try:
        d = slot["arm_descriptor"]
        g = d["geometry"]
        fixture = g["fixture"]
        if (
            d["adapter"] != "native-blocks"
            or frozen.descriptor.commitment(d) != slot["ledger_sha256"]
        ):
            raise ValueError("invalid native descriptor commitment")
        area = frozen.design.geometry(fixture, d["load"], g["cache"], g["working_set"])
        n = g["blocks"]
        if type(n) is not int or not 1 <= n <= area["blocks_per_arm"]:
            raise ValueError("invalid block bound")
        if not isinstance(records, list) or len(records) != n:
            raise ValueError("ledger count differs from geometry")
        seeds = list(frozen.design.block_seeds(d["master"], d["pair"], n))
        if slot["seed"] != seeds[0]:
            raise ValueError("slot seed mismatch")
        dimensions = (
            frozen.design.cache_geometry(
                fixture, g["working_set"], g["target_llc_bytes"], g["elements"]
            )
            if fixture in frozen.native.CPU_CASES or fixture == "scan"
            else {}
        )
        adapter = frozen.adapters[fixture]
        sequence = frozen.descriptor.LedgerSequence(fixture)
        for ordinal, (record, seed) in enumerate(zip(records, seeds, strict=True)):
            common = {
                "fixture": fixture,
                "load": d["load"],
                "cache": g["cache"],
                "working_set": g["working_set"],
                "pair": d["pair"],
                "block": ordinal,
                "seed": seed,
                **dimensions,
            }
            if not isinstance(record, dict) or set(record) != set(common) | {
                "ledger",
                "ledger_sha256",
            }:
                raise ValueError("invalid ledger record fields")
            if any(
                type(record[k]) is not type(v) or record[k] != v
                for k, v in common.items()
            ):
                raise ValueError("ledger coordinate mismatch")
            ledger = record["ledger"]
            if frozen.descriptor.commitment(ledger) != record["ledger_sha256"]:
                raise ValueError("ledger digest mismatch")
            if len(ledger["offers"]) != g["offers_per_block"]:
                raise ValueError("ledger extent mismatch")
            controls = d["controls"]
            args = SimpleNamespace(
                fixture=fixture,
                load=d["load"],
                deadline_ns=controls["deadline_ns"],
                count=(
                    None if fixture in frozen.native.PRESSURE else g["offers_per_block"]
                ),
                cutoff_ns=g["cutoff_ns"],
                elements=g["elements"],
                timeout_control=controls.get("timeout_control", False),
                no_observers=controls.get("no_observers", False),
            )
            expected, _ = frozen.native.prepare(args, adapter, area, seed, seeds[0])
            if frozen.descriptor.commitment(expected) != frozen.descriptor.commitment(
                ledger
            ):
                raise ValueError("ledger differs from native generator")
            sequence.append(ledger)
        if sequence.digests() != (
            d["ledger_sequence_sha256"],
            d["effective_work_sha256"],
        ):
            raise ValueError("ledger sequence commitment mismatch")
        return [digest.hex() for digest in sequence.effective]
    except (KeyError, TypeError, IndexError) as exc:
        raise ValueError("malformed ledger snapshot") from exc


def bind_plan(plan, records, *, frozen):
    """Return slot-ID to ordered hashes for every primary and reserve slot."""
    slots = plan["primary"] + plan["reserve"]
    if len({s["id"] for s in slots}) != len(slots) or set(records) != {
        s["id"] for s in slots
    }:
        raise ValueError("missing, extra or duplicate slots")
    return {
        slot["id"]: bind_slot(slot, records[slot["id"]], frozen=frozen)
        for slot in slots
    }
