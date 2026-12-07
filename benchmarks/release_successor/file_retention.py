"""Pinned FILE run-scoped retention ceiling diagnostic.

A witnessed atomic sample at the hard root ceiling proves the cutoff peak.
Lower samples do not bound unobserved releases and are always unavailable.
This does not establish custody, class peaks, or arm qualification.
"""

import file_input_witness
import io_input_witness


def inspect(
    ledger_bytes, ledger_sha256, capture_bytes, capture_sha256, *, cutoff_ns, **scope
):
    """Audit the frozen FILE capture and its opt-in root-account snapshots."""
    file_input_witness.inspect(
        ledger_bytes, ledger_sha256, capture_bytes, capture_sha256, **scope
    )
    trace, capture = io_input_witness.parse(
        ledger_bytes,
        ledger_sha256,
        capture_bytes,
        capture_sha256,
        max_ledger_bytes=scope["max_ledger_bytes"],
        max_capture_bytes=scope["max_capture_bytes"],
        max_offers=scope["max_offers"],
        max_window_ns=scope["max_window_ns"],
        adapter=scope["adapter"],
        native_blocks=scope["native_blocks"],
        kind="file",
    )
    return _inspect_audited(trace, capture, cutoff_ns)


def _inspect_audited(trace, capture, cutoff_ns):
    """Inspect an already pinned and frozen-audited FILE capture."""
    try:
        if type(cutoff_ns) is not int or cutoff_ns != trace["window_ns"]:
            raise ValueError("FILE cutoff mismatch")
        if capture["arena_capacity_bytes"] != 8192:
            raise ValueError("FILE root ceiling mismatch")
        witness = capture["retention_witness"]
        keys = {
            "format",
            "initial_before_ns",
            "initial_after_ns",
            "initial_bytes",
            "final_before_ns",
            "final_after_ns",
            "final_bytes",
            "samples",
        }
        if (
            type(witness) is not dict
            or set(witness) != keys
            or witness["format"] != "file-retention-ceiling-v1"
            or any(type(witness[k]) is not int for k in keys - {"format", "samples"})
            or witness["initial_bytes"] != 0
            or witness["final_bytes"] != 0
            or witness["initial_before_ns"] > witness["initial_after_ns"]
            or witness["final_before_ns"] > witness["final_after_ns"]
        ):
            raise ValueError("invalid FILE retention boundaries")
        samples = witness["samples"]
        stages, offers = capture["file_stages"], capture["offers"]
        if type(samples) is not list or len(samples) > len(trace["offers"]):
            raise ValueError("invalid FILE sample count")
        expected = [stage["id"] for stage in stages if "start_ns" in stage]
        if [
            sample.get("id") if type(sample) is dict else None for sample in samples
        ] != expected:
            raise ValueError("FILE sample coverage mismatch")
        previous = witness["initial_after_ns"]
        ceiling = False
        for sample in samples:
            if (
                set(sample) != {"id", "before_ns", "after_ns", "bytes"}
                or any(type(value) is not int for value in sample.values())
                or not 0 <= sample["id"] < len(offers)
                or sample["bytes"] not in (0, 4096, 8192)
                or sample["before_ns"] < previous
                or sample["after_ns"] < sample["before_ns"]
                or offers[sample["id"]]["attempt_ns"] > sample["before_ns"]
                or sample["after_ns"] > stages[sample["id"]]["start_ns"]
            ):
                raise ValueError("invalid FILE sample chronology")
            previous = sample["after_ns"]
            ceiling |= (
                sample["bytes"] == 8192
                and sample["before_ns"] >= 0
                and sample["after_ns"] < cutoff_ns
            )
        if (
            max((sample["bytes"] for sample in samples), default=0)
            != capture["peak_retained_bytes"]
            or any(
                stage.get("output_return_ns", witness["final_before_ns"])
                > witness["final_before_ns"]
                for stage in stages
            )
            or witness["final_after_ns"] > capture["shutdown_ns"]
        ):
            raise ValueError("FILE retention and lifecycle mismatch")
        if previous > witness["final_before_ns"]:
            raise ValueError("invalid FILE final chronology")
        exact = ceiling and witness["initial_after_ns"] <= 0
        return dict(
            format="file-retention-ceiling-diagnostic-v1",
            cutoff_ns=cutoff_ns,
            peak_retained_bytes=8192 if exact else None,
        )
    except (KeyError, TypeError, IndexError) as error:
        raise ValueError("malformed FILE retention witness") from error
