import hashlib
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import scoring


class CaptureReaderTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "nested").mkdir()
        self.file = self.root / "nested" / "capture"
        self.payload = b"verified capture" * 10000
        self.file.write_bytes(self.payload)
        self.pin = hashlib.sha256(self.payload).hexdigest()
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)

    def read(self, path="nested/capture", digest=None, limit=None):
        return scoring.read_capture_snapshot(
            self.fd,
            path,
            digest or self.pin,
            len(self.payload) if limit is None else limit,
        )

    def test_reads_pinned_snapshot(self):
        result = self.read()
        self.file.write_bytes(b"changed")
        self.assertEqual(result, self.payload)

    def test_rejects_traversal_and_invalid_paths(self):
        for path in (
            "../capture",
            "/etc/passwd",
            "nested/../nested/capture",
            "nested//capture",
            "nested/./capture",
            "nested\\capture",
            "",
        ):
            with self.subTest(path=path), self.assertRaises((ValueError, OSError)):
                self.read(path)

    def test_rejects_symlink_at_any_component(self):
        (self.root / "link").symlink_to("nested", target_is_directory=True)
        (self.root / "nested" / "link").symlink_to("capture")
        for path in ("link/capture", "nested/link"):
            with self.subTest(path=path), self.assertRaises((ValueError, OSError)):
                self.read(path)

    def test_rejects_size_and_digest_mismatch(self):
        with self.assertRaises(ValueError):
            self.read(limit=len(self.payload) - 1)
        with self.assertRaises(ValueError):
            self.read(digest="a" * 64)

    def test_rejects_mutation_and_replacement_during_read(self):
        real_read = os.read
        mutated = False

        def alter(fd, count):
            nonlocal mutated
            chunk = real_read(fd, count)
            if not mutated and chunk:
                mutated = True
                self.file.write_bytes(b"replacement")
            return chunk

        with mock.patch.object(scoring.os, "read", side_effect=alter):
            with self.assertRaises(ValueError):
                self.read()

    def test_rejects_path_replacement_during_read(self):
        replacement = self.root / "nested" / "replacement"
        replacement.write_bytes(self.payload)
        real_read = os.read
        replaced = False

        def replace(fd, count):
            nonlocal replaced
            chunk = real_read(fd, count)
            if not replaced and chunk:
                replaced = True
                replacement.replace(self.file)
            return chunk

        with mock.patch.object(scoring.os, "read", side_effect=replace):
            with self.assertRaises(ValueError):
                self.read()

    def test_spool_checks_independent_pin_and_total_bound(self):
        receipts = {
            "pairs": {
                "one": {
                    "fixed": {"path": "nested/capture", "sha256": self.pin},
                    "candidate": {"path": "nested/capture", "sha256": self.pin},
                }
            }
        }
        pins = {("one", "fixed"): self.pin, ("one", "candidate"): self.pin}
        plan = {"adapter": "synthetic-blocks"}
        directories = []

        class Scorer:
            @staticmethod
            def score(plan, copied, directory):
                directories.append(directory)
                self.assertEqual(directory.stat().st_mode & 0o777, 0o700)
                for arm in ("fixed", "candidate"):
                    source = copied["pairs"]["one"][arm]
                    self.assertNotEqual(source["path"], "nested/capture")
                    self.assertEqual(
                        (directory / source["path"]).read_bytes(), self.payload
                    )
                return {"status": "inconclusive"}

        result = scoring.score_verified_spool(
            Scorer,
            plan,
            receipts,
            self.fd,
            pins,
            len(self.payload),
            len(self.payload) * 2,
        )
        self.assertEqual(result["status"], "inconclusive")
        self.assertFalse(directories[0].exists())
        with self.assertRaises(ValueError):
            scoring.score_verified_spool(
                Scorer,
                plan,
                receipts,
                self.fd,
                pins,
                len(self.payload),
                len(self.payload) * 2 - 1,
            )
        pins[("one", "fixed")] = "b" * 64
        with self.assertRaises(ValueError):
            scoring.score_verified_spool(
                Scorer,
                plan,
                receipts,
                self.fd,
                pins,
                len(self.payload),
                len(self.payload) * 2,
            )

    def test_rejects_nonregular_file(self):
        os.mkfifo(self.root / "fifo")
        with self.assertRaises(ValueError):
            self.read("fifo")


if __name__ == "__main__":
    unittest.main()
