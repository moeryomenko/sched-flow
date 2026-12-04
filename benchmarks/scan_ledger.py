"""Fixture bounds and ledger validation shared by native replay and scoring."""

NATIVE_SCAN_SPLIT = "native-scan-dev"
MAX_OFFERS = 4096
MAX_ELEMENTS = 4096  # One registered affine segment.
MAX_WINDOW_NS = 5_000_000_000
MAX_BUFFER_ELEMENTS = 32 * 1024**2


def validate_ledger(trace):
    version, split, repeat = (trace[key] for key in ("version", "split", "repeat"))
    if not (
        type(version) is int
        and version == 1
        and split == NATIVE_SCAN_SPLIT
        and type(repeat) is int
        and repeat == 0
    ):
        raise ValueError("expected a version 1 development scan ledger")
    window, seed, elements, buffer_elements = (
        trace[key] for key in ("window_ns", "seed", "elements", "buffer_elements")
    )
    offers = trace["offers"]
    if not (
        all(type(value) is int for value in (window, seed, elements, buffer_elements))
        and 0 < window <= MAX_WINDOW_NS
        and 0 <= seed < 2**32
        and 1 <= elements <= min(MAX_ELEMENTS, buffer_elements)
        and buffer_elements <= MAX_BUFFER_ELEMENTS
        and isinstance(offers, list)
        and 1 <= len(offers) <= MAX_OFFERS
    ):
        raise ValueError("invalid native scan fixture bounds")
    previous = 0
    for index, offer in enumerate(offers):
        job_id, arrival, deadline, offset = (
            offer[key] for key in ("id", "offer_ns", "deadline_ns", "start_index")
        )
        if not (
            all(type(value) is int for value in (job_id, arrival, deadline, offset))
            and job_id == index
            and offer["kind"] == "scan"
            and previous <= arrival < window
            and 0 < deadline - arrival <= MAX_WINDOW_NS
            and 0 <= offset <= buffer_elements - elements
        ):
            raise ValueError(f"invalid native scan offer at row {index}")
        previous = arrival
