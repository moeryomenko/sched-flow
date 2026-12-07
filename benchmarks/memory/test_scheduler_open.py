#!/usr/bin/env python3
"""Smoke-check the installed-package scheduler fixture."""
import json
import subprocess
import sys


def main(binary):
    for mode in ("system", "fixed"):
        run = subprocess.run(
            [binary, "open-loop", mode, "2", "40", "100", "1000"],
            text=True,
            capture_output=True,
            check=True,
            timeout=10,
        )
        records = [json.loads(line) for line in run.stdout.splitlines()]
        summary, offers = records[0], records[1:]
        assert summary["mode"] == mode and summary["offers"] == 40
        assert not summary["timed_out"] and len(offers) == 40
        for i, offer in enumerate(offers):
            assert offer["index"] == i
            assert offer["scheduler"] == ("ts" if i % 2 == 0 else "ves")
            assert offer["scheduled_ns"] == i * 100000
            assert (
                offer["scheduled_ns"] <= offer["attempt_ns"] <= offer["completion_ns"]
            )
            assert offer["outcome"] in {"value", "busy", "full", "stopped"}
        subprocess.run(
            [binary, mode, "2", "10"], capture_output=True, check=True, timeout=10
        )
    for args in (
        ("system", "2", "10001", "1", "100"),
        ("system", "2", "2", "0", "100"),
        ("system", "2", "10000", "100000", "100"),
    ):
        assert (
            subprocess.run(
                [binary, "open-loop", *args], capture_output=True, timeout=10
            ).returncode
            == 2
        )

    for mode in ("system", "fixed"):
        run = subprocess.run(
            [binary, "open-loop", mode, "2", "4", "1000", "1000", "1", "3"],
            text=True,
            capture_output=True,
            check=True,
            timeout=10,
        )
        records = [json.loads(line) for line in run.stdout.splitlines()]
        assert records[0]["warmup_ms"] == 1 and records[0]["measurement_ms"] == 3
        assert len(records) == 5
    for args in (
        ("system", "2", "4", "1000", "1000", "1", "4"),
        ("system", "2", "4", "1000", "1000", "1", "0"),
        ("system", "2", "4", "1000", "1000", "4294967295", "3"),
        ("system", "2", "4", "1000", "1000", "1", "4294967296"),
    ):
        assert (
            subprocess.run(
                [binary, "open-loop", *args], capture_output=True, timeout=10
            ).returncode
            == 2
        )


if __name__ == "__main__":
    main(sys.argv[1])
