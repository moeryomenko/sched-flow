"""Commit to ordered whole-arm inputs before a paired benchmark is dispatched."""

import hashlib
import json


FORMAT = "paired-score-whole-arm-v1"

# These fields affect the replay, or define the observations of the synthetic
# model. Native deadlines used only by the scorer still bind the exact ledger.
WORK_FIELDS = {
    "synthetic": ("window_ns",),
    "scan": ("window_ns", "elements", "buffer_elements"),
    **dict.fromkeys(
        ("chase", "mixed", "affine-chase"),
        ("window_ns", "table_elements", "chains", "hops", "seed"),
    ),
    **dict.fromkeys(("file", "tcp"), ("window_ns",)),
    **dict.fromkeys(("cancel", "memory"), ("cutoff_ns",)),
    "shutdown": ("cutoff_ns", "seal_ns", "timeout_control"),
}
OFFER_FIELDS = {
    "synthetic": ("kind", "deadline_ns"),
    "scan": ("start_index",),
    **dict.fromkeys(("chase", "mixed", "affine-chase"), ("kind", "positions")),
    "file": ("deadline_ns",),
    "tcp": (),
    "cancel": ("kind",),
    "memory": ("kind", "unit"),
    "shutdown": (),
}


def canonical_bytes(value):
    """Encode the descriptor and ledger protocol's canonical JSON."""
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), allow_nan=False
    ).encode("ascii")


def commitment(descriptor):
    """Return the SHA-256 pin for a complete descriptor."""
    return hashlib.sha256(canonical_bytes(descriptor)).hexdigest()


def effective_ledger(ledger, fixture):
    """Project replay inputs; arbitrary ledger annotations cannot vary work."""
    if fixture not in WORK_FIELDS:
        raise ValueError(f"unknown whole-arm fixture: {fixture}")
    work = {key: ledger[key] for key in WORK_FIELDS[fixture]}
    offers = []
    for offer in ledger["offers"]:
        fields = OFFER_FIELDS[fixture]
        if fixture == "cancel" and offer["kind"] == "target":
            fields += ("target_phase", "stop_ns", "pattern")
        offers.append({key: offer[key] for key in ("id", "offer_ns", *fields)})
    work["offers"] = offers
    if fixture in ("scan", "file"):
        width = (
            25 if fixture == "scan" and ledger["buffer_elements"] > 0x1000000 else 24
        )
        work["seed"] = ledger["seed"] % (1 << width)
    elif fixture == "tcp":
        work["seed"] = ledger["seed"] % 256
    return work


class LedgerSequence:
    """Incrementally bind every ledger and detect reordered duplicate work."""

    def __init__(self, fixture):
        self.fixture = fixture
        self.ordered = hashlib.sha256()
        self.effective = []

    def append(self, ledger):
        exact = bytes.fromhex(commitment(ledger))
        effective = bytes.fromhex(commitment(effective_ledger(ledger, self.fixture)))
        self.ordered.update(exact)
        self.effective.append(effective)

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
