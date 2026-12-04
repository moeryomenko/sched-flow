"""Commit to ordered whole-arm inputs before a paired benchmark is dispatched."""

import hashlib
import json


FORMAT = "paired-score-whole-arm-v1"


def canonical_bytes(value):
    """Encode the descriptor and ledger protocol's canonical JSON."""
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), allow_nan=False
    ).encode("ascii")


def commitment(descriptor):
    """Return the SHA-256 pin for a complete descriptor."""
    return hashlib.sha256(canonical_bytes(descriptor)).hexdigest()


def effective_ledger(ledger, fixture):
    """Remove labels and canonicalize seeds where the native input wraps."""
    work = {
        key: value
        for key, value in ledger.items()
        if key
        not in ("split", "repeat", "version", "geometry", "mix_seed", "seed", "format")
    }
    if fixture in ("scan", "file"):
        width = 25 if ledger.get("buffer_elements", 0) > 0x1000000 else 24
        work["seed"] = ledger["seed"] % (1 << width)
    elif fixture == "tcp":
        work["seed"] = ledger["seed"] % 256
    elif fixture in ("mixed", "chase", "affine-chase"):
        # The seed determines the native graph independently of the offers.
        work["seed"] = ledger["seed"]
    return work


class LedgerSequence:
    """Incrementally bind every ledger and detect reordered duplicate work."""

    def __init__(self, fixture):
        self.fixture = fixture
        self.ordered = hashlib.sha256()
        self.effective = []

    def append(self, ledger):
        self.ordered.update(bytes.fromhex(commitment(ledger)))
        # Observation-only settings cannot create a new workload.
        work = effective_ledger(ledger, self.fixture)
        work.pop("no_observers", None)
        self.effective.append(bytes.fromhex(commitment(work)))

    def digests(self):
        return (
            self.ordered.hexdigest(),
            hashlib.sha256(b"".join(sorted(self.effective))).hexdigest(),
        )


def describe(
    *,
    adapter,
    case,
    load,
    pair,
    order,
    master,
    geometry,
    controls,
    build,
    arms,
    ledgers,
):
    """Build the custodian descriptor from the predeclared ordered ledgers."""
    sequence = LedgerSequence(geometry["fixture"])
    count = geometry["blocks"]
    if type(count) is not int or count < 1:
        raise ValueError("whole-arm geometry requires a positive block count")
    for index, ledger in enumerate(ledgers):
        if index >= count:
            raise ValueError("extra ledger after whole-arm geometry")
        sequence.append(ledger)
    if len(sequence.effective) != count:
        raise ValueError("ledger count differs from whole-arm geometry")
    ledger_sequence, effective_work = sequence.digests()
    return {
        "format": FORMAT,
        "adapter": adapter,
        "case": case,
        "load": load,
        "pair": pair,
        "order": order,
        "master": master,
        "geometry": geometry,
        "controls": controls,
        "build": build,
        "arms": arms,
        "ledger_sequence_sha256": ledger_sequence,
        "effective_work_sha256": effective_work,
    }
