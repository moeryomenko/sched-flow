import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

from build_receipt import validate_build_receipt


def sha(data):
    return hashlib.sha256(data).hexdigest()


class BuildReceiptTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.manifest = b"v2 manifest"
        self.spec = b"spec"
        path = Path(self.temp.name) / "manifest"
        path.write_bytes(self.manifest)
        self.calls = []
        self.host = SimpleNamespace(
            BINARIES={"binary"},
            LIBRARIES={"library": "soname"},
            MANIFEST=path,
            validate_freeze=lambda *args: self.calls.append(args),
        )
        self.files = {
            name: {"path": "/trusted/" + name, "sha256": sha(name.encode())}
            for name in (
                "binary",
                "library",
                "features.json",
                "toolchain.json",
                "build-record",
                "frozen-spec",
            )
        }
        self.files["frozen-spec"]["sha256"] = sha(self.spec)
        self.receipt = {
            "revision": "a" * 40,
            "tree": "b" * 40,
            "manifest_sha256": sha(self.manifest),
            "files": self.files,
        }
        self.phase = {
            "v2_manifest_sha256": sha(self.manifest),
            "spec_sha256": sha(self.spec),
            "candidate_revision": "a" * 40,
            "candidate_tree": "b" * 40,
        }
        self.scope = {
            "revision": "a" * 40,
            "tree": "b" * 40,
            "binaries": {"binary": self.files["binary"]["sha256"]},
            "dependencies": {"library": self.files["library"]["sha256"]},
        }

    def check(self, data=None, pin=None):
        data = json.dumps(self.receipt).encode() if data is None else data
        return validate_build_receipt(
            data,
            sha(data) if pin is None else pin,
            self.manifest,
            sha(self.manifest),
            self.spec,
            sha(self.spec),
            self.phase,
            self.scope,
            trusted_preflight=self.host,
            trusted_checkout=self.temp.name,
        )

    def test_pass_delegates_to_frozen_inspection(self):
        self.assertEqual(self.check(), self.receipt)
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(self.calls[0][2], sha(self.manifest))

    def test_mismatch_and_schema_rejected_before_inspection(self):
        self.scope["dependencies"]["library"] = "0" * 64
        with self.assertRaises(ValueError):
            self.check()
        self.assertFalse(self.calls)
        self.scope["dependencies"]["library"] = self.files["library"]["sha256"]
        self.receipt["extra"] = True
        with self.assertRaises(ValueError):
            self.check()
        self.assertFalse(self.calls)

    def test_duplicate_json_and_wrong_pin(self):
        with self.assertRaises(ValueError):
            self.check(b'{"files":{},"files":{}}')
        with self.assertRaises(ValueError):
            self.check(pin="0" * 64)

    def test_host_manifest_and_inspection_fail_closed(self):
        self.host.MANIFEST.write_bytes(b"changed")
        with self.assertRaises(ValueError):
            self.check()
        self.host.MANIFEST.write_bytes(self.manifest)

        def fail(*args):
            raise ValueError("static inspection failed")

        self.host.validate_freeze = fail
        with self.assertRaisesRegex(ValueError, "static inspection failed"):
            self.check()

    def test_candidate_and_spec_bindings(self):
        for field in (
            "candidate_revision",
            "candidate_tree",
            "spec_sha256",
            "v2_manifest_sha256",
        ):
            original = self.phase[field]
            self.phase[field] = "0" * len(original)
            with self.assertRaises(ValueError, msg=field):
                self.check()
            self.phase[field] = original
        self.assertFalse(self.calls)


if __name__ == "__main__":
    unittest.main()
