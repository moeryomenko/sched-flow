"""Bounded effective input projection for native CPU fixtures.

This describes the generated cycle and offer starts, not runtime behavior,
cache state, independently observed placement, custody or qualification.
"""

import hashlib


def project(
    trace,
    *,
    adapter,
    line_bytes,
    max_offers,
    max_elements,
    max_window_ns,
    max_projection_bytes
):
    """Project actual graph edges and ordered starts; ignore seed-only labels.

    The authenticated frozen adapter supplies validate_ledger and cycle_table.
    Counts and a conservative allocation estimate are checked before either
    ledger validation or generating the cycle. No native capture is parsed.
    """
    bounds = (max_offers, max_elements, max_window_ns, max_projection_bytes)
    if (
        any(type(x) is not int or x <= 0 for x in bounds)
        or type(line_bytes) is not int
        or not 4 <= line_bytes <= 1024
        or line_bytes & (line_bytes - 1)
    ):
        raise ValueError("invalid CPU projection bounds")
    try:
        if (
            type(trace) is not dict
            or trace.get("workload") not in ("chase", "mixed", "affine-chase")
            or type(trace.get("offers")) is not list
            or not 0 < len(trace["offers"]) <= max_offers
            or type(trace.get("table_elements")) is not int
            or not 2 <= trace["table_elements"] <= max_elements
            or type(trace.get("chains")) is not int
            or not 1 <= trace["chains"] <= 8
            or type(trace.get("window_ns")) is not int
            or not 0 < trace["window_ns"] <= max_window_ns
        ):
            raise ValueError("CPU input exceeds projection bounds")
        keys = {
            "version",
            "split",
            "workload",
            "window_ns",
            "table_elements",
            "chains",
            "hops",
            "seed",
            "offers",
        }
        if set(trace) not in (keys, keys | {"mix_seed"}) or any(
            type(row) is not dict
            or set(row) != {"id", "offer_ns", "deadline_ns", "kind", "positions"}
            or type(row["positions"]) is not list
            or len(row["positions"]) != trace["chains"]
            or type(row["kind"]) is not str
            or len(row["kind"]) > 16
            for row in trace["offers"]
        ):
            raise ValueError("unexpected CPU ledger fields")
        size = trace["table_elements"]
        count = len(trace["offers"])
        # Includes the cycle array and conservative per-offer projection storage.
        if (
            8 * size + count * (512 + 64 * trace["chains"]) + 4096
            > max_projection_bytes
        ):
            raise ValueError("CPU projection exceeds memory budget")
        adapter["validate_ledger"](trace)
        cycle = adapter["cycle_table"]
        # Bypass the frozen helper's one-entry global cache to avoid retaining
        # memory from another plan or mutating shared cache state.
        helper = getattr(cycle, "__wrapped__", cycle)
        order, _, _ = helper(size, trace["seed"], line_bytes)
        if len(order) != size:
            raise ValueError("invalid frozen cycle result")
        anchor = order.index(0)
        graph = hashlib.sha256()
        for offset in range(size):
            graph.update(int(order[(anchor + offset) % size]).to_bytes(4, "little"))
        return dict(
            format="cpu-effective-work-v1",
            workload=trace["workload"],
            window_ns=trace["window_ns"],
            table_elements=size,
            chains=trace["chains"],
            **({} if trace["workload"] == "affine-chase" else {"hops": trace["hops"]}),
            line_bytes=line_bytes,
            graph_sha256=graph.hexdigest(),
            offers=[_offer(row, order, trace) for row in trace["offers"]],
        )
    except (KeyError, TypeError, IndexError, OverflowError) as error:
        raise ValueError("malformed CPU projection input") from error


def _offer(row, order, trace):
    result = dict(id=row["id"], offer_ns=row["offer_ns"], kind=row["kind"])
    if row["kind"] == "affine":
        # The affine kernel consumes the raw source window, not graph starts.
        result.update(
            source_start=row["positions"][0],
            source_seed_mod_1024=trace["seed"] % 1024,
            elements=4096,
        )
    else:
        positions = (
            row["positions"][:1] if row["kind"] == "background" else row["positions"]
        )
        result["starts"] = [int(order[position]) for position in positions]
        if trace["workload"] == "affine-chase":
            result["hops"] = 1 if row["kind"] == "background" else trace["hops"]
    return result
