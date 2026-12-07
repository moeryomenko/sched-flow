"""Exercise the pressure smoke validator without a native allocator."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SMOKE = Path(__file__).with_name("memory") / "pressure_test.py"
FAKE = """\
import json
import os
import sys
import time

case, mode = os.environ["PRESSURE_CASE"], sys.argv[1]
if mode == "invalid":
    sys.exit(0 if case == "invalid-cli" else 2)

result = dict(mode=mode, ceiling_bytes=1048576, requested_bytes=1572864,
              successes=12, failures=0, peak_live_bytes=1048576,
              live_before_purge_bytes=524288, final_live_bytes=0,
              data_valid=True, pressure=None)
result["allocation_provenance"] = dict(slab=0, extent=0, system=12)
if mode == "fixed":
    result["allocation_provenance"] = dict(slab=0, extent=12, system=0)
    pressure = dict(inspected_pages=512, advised_pages=128,
                    deferred=False, failed=False)
    result["pressure"] = pressure
    changes = {
        "null-fixed": dict(pressure=None),
        "zero-successes": dict(successes=0, failures=12),
        "zero-peak": dict(peak_live_bytes=0),
        "invalid-data": dict(data_valid=False),
        "truthy-data": dict(data_valid=1),
        "live-leak": dict(final_live_bytes=131072),
        "negative-counter": dict(failures=-1, successes=13),
        "boolean-counter": dict(successes=11, failures=True),
        "request-count": dict(successes=11),
        "requested-bytes": dict(requested_bytes=1572865),
        "unaccounted-peak": dict(peak_live_bytes=1048575),
        "bad-before": dict(live_before_purge_bytes=1048576),
    }
    result.update(changes.get(case, {}))
    if case == "bad-provenance":
        result["allocation_provenance"] = dict(slab=0, extent=11, system=1)
    if case == "boolean-provenance":
        result["allocation_provenance"] = dict(slab=False, extent=12, system=0)
    pressure.update({
        "zero-advice": dict(advised_pages=0),
        "over-budget": dict(inspected_pages=513),
        "over-inspected": dict(advised_pages=513),
        "advice-failed": dict(failed=True),
        "boolean-advice": dict(advised_pages=True),
    }.get(case, {}))
    if case == "timeout":
        time.sleep(11)
    if case == "nonzero":
        print(json.dumps(result))
        sys.exit(1)
    if case == "nonstandard-json":
        result["extra"] = float("nan")
    if case == "malformed":
        print("{")
        sys.exit()
elif case == "system-pressure":
    result["pressure"] = {}
print(json.dumps(result))
"""


@unittest.skipUnless(os.name == "posix", "fake executable uses a POSIX shebang")
class PressureSmokeTest(unittest.TestCase):
    def test_fake_executable_matrix(self):
        cases = {
            "valid": None,
            "null-fixed": "fixed.pressure",
            "zero-advice": "advised_pages",
            "zero-successes": "successes",
            "zero-peak": "peak_live_bytes",
            "invalid-data": "data_valid",
            "truthy-data": "data_valid",
            "live-leak": "final_live_bytes",
            "negative-counter": "failures",
            "boolean-counter": "failures",
            "request-count": "request count",
            "requested-bytes": "requested_bytes",
            "unaccounted-peak": "peak_live_bytes",
            "bad-before": "live_before_purge_bytes",
            "malformed": "JSON",
            "nonstandard-json": "JSON",
            "timeout": "timed out",
            "nonzero": "exited 1",
            "invalid-cli": "expected exit 2",
            "over-budget": "inspected_pages",
            "over-inspected": "advised_pages",
            "advice-failed": "failed",
            "boolean-advice": "advised_pages",
            "system-pressure": "system.pressure",
            "bad-provenance": "allocation_provenance",
            "boolean-provenance": "allocation_provenance.slab",
        }
        with tempfile.TemporaryDirectory() as directory:
            fake = Path(directory) / "pressure"
            fake.write_text(f"#!{sys.executable}\n{FAKE}", encoding="utf-8")
            fake.chmod(0o700)
            for options in ([], ["-O"]):
                for case, diagnostic in cases.items():
                    with self.subTest(options=options, case=case):
                        run = subprocess.run(
                            [sys.executable, *options, str(SMOKE), str(fake)],
                            env=dict(os.environ, PRESSURE_CASE=case),
                            capture_output=True,
                            text=True,
                            timeout=20,
                        )
                        if diagnostic is None:
                            self.assertEqual(run.returncode, 0, run.stderr)
                        else:
                            self.assertEqual(run.returncode, 1, run.stderr)
                            self.assertIn(diagnostic, run.stderr)


if __name__ == "__main__":
    unittest.main()
