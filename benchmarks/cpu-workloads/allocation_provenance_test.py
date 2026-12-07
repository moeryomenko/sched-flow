#!/usr/bin/env python3
"""Check allocation provenance in short native development captures."""
import json
import subprocess
import sys

binary = sys.argv[1]
for mode in ("system", "fixed-fallback"):
    command = [
        binary,
        "1",
        "fixed2",
        "50",
        "0",
        "1",
        "32",
        "allocation-" + mode,
        "0",
        "42",
        "10",
    ]
    run = subprocess.run(command, capture_output=True, text=True)
    if run.returncode == 77:
        print(run.stderr, file=sys.stderr, end="")
        sys.exit(77)
    run.check_returncode()
    rows = [json.loads(line) for line in run.stdout.splitlines()]
    core = next(row for row in rows if row["type"] == "core")
    origin = core["allocation_provenance"]
    assert core["completed"] > 0 and core["failed"] == 0
    assert origin["failures"] == 0
    assert (
        sum(origin[key] for key in ("slab", "extent", "system")) == origin["successes"]
    )
    assert origin["successes"] == 32 * core["completed"]
    if mode == "system":
        assert origin["system"] == origin["successes"]
