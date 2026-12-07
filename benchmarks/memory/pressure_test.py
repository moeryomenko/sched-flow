#!/usr/bin/env python3
"""Smoke-check the installed-package pressure fixture."""
import json
import subprocess
import sys

exe = sys.argv[1]
results = {}
for mode in ("system", "fixed"):
    run = subprocess.run([exe, mode], check=True, capture_output=True, text=True)
    results[mode] = json.loads(run.stdout)
    result = results[mode]
    assert result["mode"] == mode
    assert result["requested_bytes"] == 12 * 128 * 1024
    assert result["successes"] + result["failures"] == 12
    origins = result["allocation_provenance"]
    assert set(origins) == {"slab", "extent", "system"}
    assert all(isinstance(value, int) and value >= 0 for value in origins.values())
    assert sum(origins.values()) == result["successes"]
    if mode == "system":
        assert origins["system"] == result["successes"]
    assert result["peak_live_bytes"] <= result["ceiling_bytes"] == 1024 * 1024
    assert result["final_live_bytes"] == 0 and result["data_valid"]
assert results["system"]["pressure"] is None
pressure = results["fixed"]["pressure"]
if pressure is not None:
    assert pressure["inspected_pages"] <= 512
    assert pressure["advised_pages"] <= pressure["inspected_pages"]
    assert not pressure["failed"]
assert subprocess.run([exe, "invalid"], capture_output=True).returncode == 2
