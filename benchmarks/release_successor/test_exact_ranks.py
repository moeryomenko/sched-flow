import itertools
import os
from pathlib import Path
import random
import runpy
import sys
import tempfile
import unittest
from unittest.mock import patch

import exact_ranks


def expected(values):
    ordered = sorted(values)
    n = len(ordered)
    result = dict(
        scope="test",
        n=n,
        max=ordered[-1] if n else None,
        p50=None,
        p90=None,
        p95=None,
        p99=None,
        **{"p99.99": None, "p99.999": None},
    )
    if n:
        result.update(
            p50=ordered[(n + 1) // 2 - 1],
            p90=ordered[(9 * n + 9) // 10 - 1],
            p95=ordered[(95 * n + 99) // 100 - 1],
        )
        for name, floor in exact_ranks.FLOORS.items():
            if n >= floor:
                result[name] = ordered[n - n // (floor // 100) - 1]
    return result


class ExactRanksTest(unittest.TestCase):
    def run_scope(self, values, n, directory, **overrides):
        options = dict(
            scratch_dir=directory,
            max_samples=n,
            max_scratch_bytes=8 * n,
            max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
        )
        options.update(overrides)
        return exact_ranks.select("test", values, **options)

    def test_exact_parity_ties_extremes_and_random(self):
        rng = random.Random(42)
        cases = [
            [],
            [0],
            [2, 0, 2, 0, (1 << 63) - 1, 7],
            [rng.randrange(11) for _ in range(10001)],
            [rng.randrange(1 << 63) for _ in range(12345)],
        ]
        with tempfile.TemporaryDirectory() as directory:
            for values in cases:
                with self.subTest(n=len(values)):
                    self.assertEqual(
                        self.run_scope(iter(values), len(values), directory),
                        expected(values),
                    )
                    self.assertEqual(list(Path(directory).iterdir()), [])

    def test_all_floors_and_preceding_counts(self):
        # Ties make every selected rank known without allocating a Python list.
        with tempfile.TemporaryDirectory() as directory:
            for floor in (10000, 1000000):
                for n in (floor - 1, floor):
                    with self.subTest(n=n):
                        high = n // (floor // 100) + 1 if n == floor else 0
                        values = itertools.chain(
                            itertools.repeat(0, n - high), itertools.repeat(1, high)
                        )
                        result = self.run_scope(values, n, directory)
                        self.assertEqual(result["n"], n)
                        for name, minimum in exact_ranks.FLOORS.items():
                            want = (
                                (1 if high and minimum == floor else 0)
                                if n >= minimum
                                else None
                            )
                            self.assertEqual(result[name], want)
                        self.assertEqual(list(Path(directory).iterdir()), [])

    def test_deep_floor_rank_without_spooling(self):
        self.assertNotIn("p99.999", exact_ranks._ranks(9_999_999))
        self.assertEqual(exact_ranks._ranks(10_000_000)["p99.999"], 9_999_899)

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_DEEP_RANK_TEST") == "1",
        "set SCHED_FLOW_DEEP_RANK_TEST=1 for 10M stress",
    )
    def test_ten_million_floor_stress(self):
        with tempfile.TemporaryDirectory() as directory:
            for n in (9_999_999, 10_000_000):
                high = 101 if n == 10_000_000 else 0
                values = itertools.chain(
                    itertools.repeat(0, n - high), itertools.repeat(1, high)
                )
                result = self.run_scope(values, n, directory)
                self.assertEqual(result["p99.999"], 1 if high else None)
                self.assertEqual(result["p99.99"], 0)
                self.assertEqual(list(Path(directory).iterdir()), [])

    def test_frozen_distribution_parity(self):
        bench = Path(__file__).resolve().parents[1]
        with patch.object(sys, "path", [str(bench / "paired-score"), *sys.path]):
            frozen = runpy.run_path(str(bench / "paired-score" / "whole_arms.py"))[
                "Distribution"
            ]()
        rng = random.Random(18)
        values = [rng.randrange(100) for _ in range(10007)]
        for value in values:
            frozen.append(value)
        with tempfile.TemporaryDirectory() as directory:
            actual = self.run_scope(iter(values), len(values), directory)
        actual.pop("scope")
        self.assertEqual(actual, frozen.report())

    def test_bounds_and_cleanup_on_input_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            for values, n, change in (
                ([0, 1], 1, {}),
                ([0, 1], 2, dict(max_scratch_bytes=15)),
                ([True], 1, {}),
                ([-1], 1, {}),
                ([1 << 63], 1, {}),
                ([1], 1, dict(max_working_bytes=exact_ranks.MIN_WORKING_BYTES - 1)),
            ):
                with self.subTest(values=values, change=change), self.assertRaises(
                    ValueError
                ):
                    self.run_scope(iter(values), n, directory, **change)
                self.assertEqual(list(Path(directory).iterdir()), [])

            def broken():
                yield 1
                raise RuntimeError("source failed")

            with self.assertRaises(RuntimeError):
                self.run_scope(broken(), 2, directory)
            self.assertEqual(list(Path(directory).iterdir()), [])
            with patch.object(
                exact_ranks.tempfile, "TemporaryFile", side_effect=OSError("disk")
            ):
                with self.assertRaises(OSError):
                    self.run_scope([1], 1, directory)
            self.assertEqual(list(Path(directory).iterdir()), [])
            actual = tempfile.TemporaryFile(mode="w+b", dir=directory)

            class ShortWrite:
                def __enter__(self):
                    return self

                def __exit__(self, *_):
                    actual.close()

                def write(self, _):
                    return 0

            with patch.object(
                exact_ranks.tempfile, "TemporaryFile", return_value=ShortWrite()
            ):
                with self.assertRaises(OSError):
                    self.run_scope([1], 1, directory)
            self.assertTrue(actual.closed)
            self.assertEqual(list(Path(directory).iterdir()), [])


if __name__ == "__main__":
    unittest.main()
