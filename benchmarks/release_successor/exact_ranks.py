"""Bounded exact rank selection for one independently audited scope.

This module does not authenticate samples, establish coverage, or score a
release. The caller supplies one complete scope and independently authorizes
its count, scratch and working-buffer limits. Iterator-owned memory, Python
runtime overhead, filesystem metadata and operating-system page cache are not
included in the working-buffer limit.
"""

from array import array
import struct
import tempfile

MIN_WORKING_BYTES = 1024 * 1024
READ_BYTES = 64 * 1024
MAX_INT64 = (1 << 63) - 1
FLOORS = {"p99": 10_000, "p99.99": 1_000_000, "p99.999": 10_000_000}
_RECORD = struct.Struct("<q")


def _ranks(count):
    ranks = {
        "p50": (count + 1) // 2 - 1,
        "p90": (9 * count + 9) // 10 - 1,
        "p95": (95 * count + 99) // 100 - 1,
    }
    ranks.update(
        {
            name: count - count // (floor // 100) - 1
            for name, floor in FLOORS.items()
            if count >= floor
        }
    )
    return ranks


def select(
    scope, samples, *, scratch_dir, max_samples, max_scratch_bytes, max_working_bytes
):
    """Return frozen exact percentile ranks for one scope, using a private spool.

    This radix selector has no merge fan-in: it uses at most eight sequential
    passes over fixed-width records and at most six 256-bin counters per pass.
    Scratch usage is exactly eight bytes per accepted observation (excluding
    filesystem metadata). The working-buffer bound reserves one MiB for the
    read buffer, counters and selector bookkeeping; it is not an RSS limit.
    The input iterable itself must also be independently bounded by the caller.
    """
    if (
        type(scope) is not str
        or not scope
        or len(scope) > 256
        or scratch_dir is None
        or type(max_samples) is not int
        or not 0 <= max_samples <= MAX_INT64
        or type(max_scratch_bytes) is not int
        or not 0 <= max_scratch_bytes <= MAX_INT64
        or type(max_working_bytes) is not int
        or max_working_bytes < MIN_WORKING_BYTES
    ):
        raise ValueError("invalid exact-rank scope or resource bound")
    count, maximum = 0, None
    with tempfile.TemporaryFile(mode="w+b", dir=scratch_dir) as spool:
        for value in samples:
            if type(value) is not int or not 0 <= value <= MAX_INT64:
                raise ValueError("exact-rank observation is not a nonnegative int64")
            if count >= max_samples or (count + 1) * _RECORD.size > max_scratch_bytes:
                raise ValueError("exact-rank observation or scratch bound exceeded")
            if spool.write(_RECORD.pack(value)) != _RECORD.size:
                raise OSError("short exact-rank spool write")
            count += 1
            maximum = value if maximum is None else max(maximum, value)
        spool.flush()
        report = dict(
            scope=scope,
            n=count,
            max=maximum,
            p50=None,
            p90=None,
            p95=None,
            p99=None,
            **{"p99.99": None, "p99.999": None},
        )
        if count == 0:
            return report
        ranks = _ranks(count)
        active = {0: ranks}
        for step in range(8):
            counters = {prefix: array("Q", [0]) * 256 for prefix in active}
            spool.seek(0)
            seen = 0
            while chunk := spool.read(READ_BYTES):
                if len(chunk) % _RECORD.size:
                    raise ValueError("truncated exact-rank spool")
                for (value,) in _RECORD.iter_unpack(chunk):
                    seen += 1
                    prefix = value >> (64 - 8 * step)
                    bucket_counts = counters.get(prefix)
                    if bucket_counts is not None:
                        bucket_counts[(value >> (56 - 8 * step)) & 255] += 1
            if seen != count:
                raise ValueError("incomplete exact-rank spool")
            following = {}
            for prefix, wanted in active.items():
                buckets = counters[prefix]
                for name, rank in wanted.items():
                    cumulative = 0
                    for bucket, amount in enumerate(buckets):
                        if rank < cumulative + amount:
                            child = (prefix << 8) | bucket
                            following.setdefault(child, {})[name] = rank - cumulative
                            break
                        cumulative += amount
                    else:
                        raise ValueError("exact-rank spool lost an observation")
            active = following
        for value, wanted in active.items():
            for name in wanted:
                report[name] = value
        return report
