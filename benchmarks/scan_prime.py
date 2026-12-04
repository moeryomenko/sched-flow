"""Verify the bounded native scan's binary32 cache-prime receipt."""

import struct


def _floor_moments(count, slope, offset, modulus):
    """Return sums of q, i*q and q*q for q = floor((slope*i + offset)/modulus)."""
    slope_units, slope = divmod(slope, modulus)
    offset_units, offset = divmod(offset, modulus)
    indices = count * (count - 1) // 2
    squared_indices = indices * (2 * count - 1) // 3
    height = (slope * (count - 1) + offset) // modulus
    total = weighted = squares = 0
    if height:
        # Swap axes: the first i with q >= j is ceil((modulus*j - offset)/slope).
        # Sum the suffix starting there; j runs from 1 through height.
        first, weighted_first, squared_first = _floor_moments(
            height, modulus, modulus - offset + slope - 1, slope
        )
        total = count * height - first
        weighted = indices * height - (squared_first - first) // 2
        squares = count * height**2 - (2 * weighted_first + first)
    # Restore the integer slope and offset stripped before the axis swap.
    return (
        total + slope_units * indices + offset_units * count,
        weighted + slope_units * squared_indices + offset_units * indices,
        squares
        + 2 * (slope_units * weighted + offset_units * total)
        + slope_units**2 * squared_indices
        + 2 * slope_units * offset_units * indices
        + offset_units**2 * count,
    )


def warm_prime_sum(ledger, line_bytes):
    """Exact unsigned sum for a validated ledger and cache-line width.

    The seed/extent recipe is from scan.cpp, and the sampled indices match
    cpu_fixture::prepare_cache. Work is bounded by the binary32 exponent bins
    and Euclidean recursion, with no source buffer or per-line iteration.
    """
    size, seed = ledger["buffer_elements"], ledger["seed"]
    stride = line_bytes // 4
    count = (size + stride - 1) // stride
    half_step = int(size > 1 << 24)
    midpoint = 1 << (23 + half_step)
    modulus = 2 * midpoint
    multiplier = 0x9E3779
    slope = multiplier * stride
    quotients, weighted, squares = _floor_moments(count, slope, seed, modulus)
    all_residues = slope * count * (count - 1) // 2 + seed * count - modulus * quotients

    def below(limit):
        # Raising the offset by modulus-limit increments q exactly when the
        # residue is >= limit. The square difference there is 2*q + 1.
        raised, raised_weighted, raised_squares = _floor_moments(
            count, slope, seed + modulus - limit, modulus
        )
        above_count = raised - quotients
        above_quotients = (raised_squares - squares - above_count) // 2
        above_sum = (
            slope * (raised_weighted - weighted)
            + seed * above_count
            - modulus * above_quotients
        )
        return count - above_count, all_residues - above_sum

    # Within each exponent bin the fraction bits are linear in the magnitude.
    # Count members and sum magnitudes from two residue-prefix queries.
    total = 0
    for exponent in range(midpoint.bit_length()):
        lo = 1 << exponent
        exponent_bits = (127 + exponent - half_step) << 23
        for negative in (False, True):
            hi = min(2 * lo, midpoint + int(negative))
            if lo >= hi:
                continue
            if negative:
                first, last = midpoint - hi + 1, midpoint - lo + 1
            else:
                first, last = midpoint + lo, midpoint + hi
            before_count, before_sum = below(first)
            last_count, last_sum = below(last)
            members = last_count - before_count
            magnitude_sum = last_sum - before_sum - midpoint * members
            if negative:
                magnitude_sum = -magnitude_sum
            total += ((int(negative) << 31) | exponent_bits) * members
            # At exponent 24 only -2**24 is possible and its mantissa is zero.
            if exponent <= 23:
                total += (magnitude_sum - lo * members) << (23 - exponent)

    # Native priming always includes table.back(), including when the stride
    # loop already read it. Both representations and the sum fit exactly.
    last_value = ((multiplier * (size - 1) + seed) % modulus - midpoint) / (
        1 << half_step
    )
    return total + struct.unpack("<I", struct.pack("<f", last_value))[0]
