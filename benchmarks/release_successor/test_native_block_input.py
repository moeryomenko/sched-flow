import copy
import hashlib
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import native_block_input
import scoring
from test_native_matrix import inputs, assemble


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode()


class BlockInputTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)
        self.args = inputs()
        self.expected, self.matrix, self.limits, _ = self.args
        self.cells, self.pins = [], {}
        for n, cell in enumerate(self.matrix):
            plan = cell["plan"]
            indexes = []
            for i, (slot, capture) in enumerate(zip(plan["slots"], cell["captures"])):
                paths = {}
                for arm in ("fixed", "candidate"):
                    block_name = f"block-{n}-{i}-{arm}"
                    block = capture["arms"][arm][0]
                    (self.root / block_name).write_bytes(block)
                    index = dict(
                        format="successor-native-arm-block-index-v1",
                        phase=plan["phase"],
                        cell=plan["cell"],
                        slot=slot["id"],
                        coordinate=i,
                        order=slot["order"],
                        arm=arm,
                        blocks=[
                            dict(
                                ordinal=0,
                                path=block_name,
                                sha256=hashlib.sha256(block).hexdigest(),
                            )
                        ],
                    )
                    name = f"index-{n}-{i}-{arm}"
                    raw = encoded(index)
                    (self.root / name).write_bytes(raw)
                    paths[arm] = name
                    self.pins[(plan["phase"], *plan["cell"], slot["id"], arm)] = (
                        hashlib.sha256(raw).hexdigest()
                    )
                indexes.append(
                    dict(id=slot["id"], coordinate=i, order=slot["order"], arms=paths)
                )
            self.cells.append(dict(plan=plan, indexes=indexes))
        self.bounds = dict(index_bytes=20000, block_bytes=1000000, total_bytes=3000000)

    def load(self):
        return native_block_input.load(
            self.fd, self.expected, self.cells, self.pins, self.limits, self.bounds
        )

    def rewrite(self, name, mutate):
        path = self.root / name
        index = json.loads(path.read_bytes())
        mutate(index)
        raw = encoded(index)
        path.write_bytes(raw)
        identity = (index["phase"], *index["cell"], index["slot"], index["arm"])
        self.pins[identity] = hashlib.sha256(raw).hexdigest()

    def test_pinned_load_feeds_existing_coordinator(self):
        result = self.load()
        for cell, snapshot in zip(self.matrix, result["cells"]):
            self.assertEqual(cell["pins"], snapshot["pins"])
            self.assertEqual(cell["captures"], snapshot["captures"])
            cell.update(snapshot)
        with patch("pressure_replay.bind", return_value={}):
            report = assemble(self.args)
        self.assertEqual(len(report["cells"]), 2)

    def test_rejects_bad_pin_scope_and_late_index_before_block_reads(self):
        self.rewrite("index-1-5-candidate", lambda x: x.update(coordinate=0))
        real = scoring.read_capture_snapshot
        paths = []

        def observe(fd, path, digest, limit):
            paths.append(path)
            return real(fd, path, digest, limit)

        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaises(ValueError):
                self.load()
        self.assertTrue(paths)
        self.assertTrue(all(path.startswith("index-") for path in paths))

    def test_rejects_bad_scope_path_symlink_and_budget(self):
        self.cells[0]["indexes"][0]["arms"]["fixed"] = "../escape"
        with self.assertRaises(ValueError):
            self.load()
        self.cells[0]["indexes"][0]["arms"]["fixed"] = "index-0-0-fixed"
        self.bounds["total_bytes"] = 1
        with self.assertRaises(ValueError):
            self.load()
        self.bounds["total_bytes"] = 3000000
        path = self.root / "block-0-0-fixed"
        path.unlink()
        path.symlink_to("index-0-0-fixed")
        with self.assertRaises((ValueError, OSError)):
            self.load()

    def test_duplicate_and_tampered_block_rejected(self):
        self.rewrite(
            "index-0-1-fixed",
            lambda x: x["blocks"].__setitem__(
                0,
                dict(
                    ordinal=0,
                    path="block-0-0-fixed",
                    sha256=hashlib.sha256(
                        (self.root / "block-0-0-fixed").read_bytes()
                    ).hexdigest(),
                ),
            ),
        )
        with self.assertRaisesRegex(ValueError, "reused"):
            self.load()

    def test_wrong_ordinal_and_mismatched_hash(self):
        self.rewrite("index-0-0-fixed", lambda x: x["blocks"][0].update(ordinal=1))
        with self.assertRaises(ValueError):
            self.load()
        self.rewrite(
            "index-0-0-fixed",
            lambda x: x["blocks"][0].update(ordinal=0, sha256="0" * 64),
        )
        with self.assertRaises(ValueError):
            self.load()

    def test_pin_coverage_and_digest(self):
        pins = copy.deepcopy(self.pins)
        self.pins.pop(next(iter(self.pins)))
        with self.assertRaises(ValueError):
            self.load()
        self.pins = pins
        key = next(iter(self.pins))
        self.pins[key] = "0" * 64
        with self.assertRaises(ValueError):
            self.load()


if __name__ == "__main__":
    unittest.main()
