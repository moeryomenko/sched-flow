import json
import sys
import unittest
from pathlib import Path


MANIFEST = Path(sys.argv.pop(1))
COUNTERS = sys.argv.pop(1) == "1"


class PackageIdentityTest(unittest.TestCase):
    def test_instrumented_package_has_nonrelease_identity(self):
        metadata = json.loads(MANIFEST.read_text())
        if COUNTERS:
            self.assertEqual(metadata["schema_version"], 0)
            self.assertEqual(metadata["diagnostic_only"], "PERF-OBS-02")
            self.assertIs(metadata["release_eligible"], False)
        else:
            self.assertEqual(metadata["schema_version"], 1)
            self.assertNotIn("diagnostic_only", metadata)


if __name__ == "__main__":
    unittest.main()
