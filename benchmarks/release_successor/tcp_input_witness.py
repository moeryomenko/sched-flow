"""Pinned parser-input diagnostics for the ordinary TCP development producer.

This records the producer's parsed input and frozen adapter audit, not network
isolation, execution identity, independent custody or release qualification.
"""

import io_input_witness

MAX_LEDGER_BYTES = io_input_witness.MAX_LEDGER_BYTES
MAX_CAPTURE_BYTES = io_input_witness.MAX_CAPTURE_BYTES


def inspect(
    ledger_bytes,
    ledger_sha256,
    capture_bytes,
    capture_sha256,
    *,
    max_ledger_bytes,
    max_capture_bytes,
    max_offers,
    max_window_ns,
    adapter,
    native_blocks,
    cpu,
    arm,
):
    """Reconcile a pinned ledger, parsed-input witness and native capture.

    adapter is independently trusted frozen TCP adapter code (a runpy mapping),
    and native_blocks is the independently trusted frozen audit module. The
    exact ledger and capture pins, CPU, arm and bounds are caller authenticated.
    Only parsed inputs and reported native observations are checked.
    """
    if type(cpu) is not int or cpu < 0 or arm not in ("one-shot", "multishot"):
        raise ValueError("invalid TCP scope")
    trace, capture = io_input_witness.parse(
        ledger_bytes,
        ledger_sha256,
        capture_bytes,
        capture_sha256,
        max_ledger_bytes=max_ledger_bytes,
        max_capture_bytes=max_capture_bytes,
        max_offers=max_offers,
        max_window_ns=max_window_ns,
        adapter=adapter,
        native_blocks=native_blocks,
        kind="tcp",
    )
    try:
        resources, status, effective = native_blocks.inspect_capture(
            "tcp", adapter, trace, capture, {"cpu": cpu}, dict(mode=arm, prefetch=None)
        )
        return dict(
            format="successor-tcp-input-diagnostic-v1",
            input_binding="producer-parsed-input-v1",
            requested_arm=arm,
            status=status,
            effective=effective,
            resources=resources,
        )
    except (KeyError, TypeError) as error:
        raise ValueError("malformed TCP input or capture") from error
