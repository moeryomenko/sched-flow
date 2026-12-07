import copy
import hashlib
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

import native_block_input
import native_index_store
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

    def chunk_all(self):
        for cell in self.cells:
            plan = cell["plan"]
            for slot, entry in zip(plan["slots"], cell["indexes"], strict=True):
                for arm, name in entry["arms"].items():
                    path = self.root / name
                    root = json.loads(path.read_bytes())
                    blocks = root.pop("blocks")
                    chunk_name = "chunk-" + name
                    body = encoded(
                        dict(
                            format="successor-native-arm-block-chunk-v1",
                            start=0,
                            blocks=blocks,
                        )
                    )
                    (self.root / chunk_name).write_bytes(body)
                    root.update(
                        format="successor-native-arm-block-index-v2",
                        chunks=[
                            dict(
                                start=0,
                                count=len(blocks),
                                path=chunk_name,
                                sha256=hashlib.sha256(body).hexdigest(),
                            )
                        ],
                    )
                    raw = encoded(root)
                    path.write_bytes(raw)
                    self.pins[(plan["phase"], *plan["cell"], slot["id"], arm)] = (
                        hashlib.sha256(raw).hexdigest()
                    )

    def load_chunked(self, **overrides):
        options = dict(
            chunked_limits=dict(
                chunk_bytes=20000,
                max_chunks=100,
                max_records=100,
                max_metadata_bytes=100000,
            )
        )
        options.update(overrides)
        return native_block_input.load(
            self.fd,
            self.expected,
            self.cells,
            self.pins,
            self.limits,
            self.bounds,
            **options,
        )

    def test_chunked_opt_in_and_stream_order(self):
        baseline = self.load()
        self.chunk_all()
        with self.assertRaises(ValueError):
            self.load()
        result = self.load_chunked()
        self.assertEqual(result["cells"], baseline["cells"])
        seen = []
        completed = self.load_chunked(
            stream_sink=lambda meta, raw: seen.append((meta["ordinal"], raw))
        )
        self.assertEqual(completed["blocks"], len(seen))
        self.assertTrue(all(ordinal == 0 for ordinal, _ in seen))

    def test_large_chunked_ordinal_coverage(self):
        self.expected = self.expected[:1]
        self.cells = self.cells[:1]
        plan = self.cells[0]["plan"]
        self.pins = {
            key: pin for key, pin in self.pins.items() if list(key[1:4]) == plan["cell"]
        }
        plan["geometry"]["blocks"] = 100
        for key in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            self.limits[key] *= 100
        for slot, entry in zip(plan["slots"], self.cells[0]["indexes"], strict=True):
            slot["blocks"] = [copy.deepcopy(slot["blocks"][0]) for _ in range(100)]
            for arm, index_name in entry["arms"].items():
                index = json.loads((self.root / index_name).read_bytes())
                base = (self.root / index["blocks"][0]["path"]).read_bytes()
                chunks = []
                for start in range(0, 100, 10):
                    blocks = []
                    for ordinal in range(start, start + 10):
                        name = f"large-{slot['id']}-{arm}-{ordinal}"
                        data = base + str(ordinal).encode()
                        (self.root / name).write_bytes(data)
                        blocks.append(
                            dict(
                                ordinal=ordinal,
                                path=name,
                                sha256=hashlib.sha256(data).hexdigest(),
                            )
                        )
                    name = f"chunk-large-{slot['id']}-{arm}-{start}"
                    raw = encoded(
                        dict(
                            format="successor-native-arm-block-chunk-v1",
                            start=start,
                            blocks=blocks,
                        )
                    )
                    (self.root / name).write_bytes(raw)
                    chunks.append(
                        dict(
                            start=start,
                            count=10,
                            path=name,
                            sha256=hashlib.sha256(raw).hexdigest(),
                        )
                    )
                index.pop("blocks")
                index.update(
                    format="successor-native-arm-block-index-v2", chunks=chunks
                )
                raw = encoded(index)
                (self.root / index_name).write_bytes(raw)
                self.pins[(plan["phase"], *plan["cell"], slot["id"], arm)] = (
                    hashlib.sha256(raw).hexdigest()
                )
        opts = dict(
            chunk_bytes=20000,
            max_chunks=120,
            max_records=1200,
            max_metadata_bytes=1000000,
        )
        seen = []
        result = self.load_chunked(
            chunked_limits=opts,
            distinct_blocks=True,
            stream_sink=lambda meta, data: seen.append(meta["ordinal"]),
        )
        self.assertEqual(result["blocks"], 1200)
        self.assertEqual(seen, list(range(100)) * 12)
        seen.clear()
        scratch = dict(directory=str(self.root), max_bytes=4 * 1024 * 1024)
        result = self.load_chunked(
            chunked_limits=opts,
            distinct_blocks=True,
            disk_scratch=scratch,
            stream_sink=lambda meta, data: seen.append(meta["ordinal"]),
        )
        self.assertEqual(result["blocks"], 1200)
        self.assertEqual(seen, list(range(100)) * 12)
        self.assertFalse(list(self.root.glob("sched-index-*")))
        seen.clear()
        scratch["max_bytes"] = 65536
        with self.assertRaisesRegex(ValueError, "scratch"):
            self.load_chunked(
                chunked_limits=opts,
                distinct_blocks=True,
                disk_scratch=scratch,
                stream_sink=lambda meta, data: seen.append(meta["ordinal"]),
            )
        self.assertFalse(seen)
        self.assertFalse(list(self.root.glob("sched-index-*")))

    def test_chunk_reads_obey_index_file_cap(self):
        self.chunk_all()
        read = scoring.read_capture_snapshot
        limits = []

        def observe(fd, name, pin, maximum):
            if name.startswith("chunk-"):
                limits.append(maximum)
            return read(fd, name, pin, maximum)

        opts = dict(
            chunk_bytes=1000000,
            max_chunks=100,
            max_records=100,
            max_metadata_bytes=100000,
        )
        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            self.load_chunked(chunked_limits=opts)
        self.assertTrue(limits)
        self.assertTrue(all(limit <= self.bounds["index_bytes"] for limit in limits))

    def test_late_chunk_failure_precedes_payload_and_sink(self):
        self.chunk_all()
        path = self.root / "chunk-index-1-5-candidate"
        path.write_bytes(path.read_bytes() + b" ")
        seen = []
        read = scoring.read_capture_snapshot

        def observe(fd, name, pin, limit):
            seen.append(name)
            return read(fd, name, pin, limit)

        sink = Mock()
        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaises(ValueError):
                self.load_chunked(stream_sink=sink)
        sink.assert_not_called()
        self.assertFalse(any(name.startswith("block-") for name in seen))

    def test_chunk_ranges_budgets_and_paths_fail_closed(self):
        self.chunk_all()
        for limit in (
            dict(
                chunk_bytes=1,
                max_chunks=100,
                max_records=100,
                max_metadata_bytes=100000,
            ),
            dict(
                chunk_bytes=20000,
                max_chunks=1,
                max_records=100,
                max_metadata_bytes=100000,
            ),
            dict(
                chunk_bytes=20000,
                max_chunks=100,
                max_records=1,
                max_metadata_bytes=100000,
            ),
            dict(
                chunk_bytes=20000, max_chunks=100, max_records=100, max_metadata_bytes=1
            ),
        ):
            with self.subTest(limit=limit), self.assertRaises(ValueError):
                self.load_chunked(chunked_limits=limit)
        self.rewrite("index-1-5-candidate", lambda x: x["chunks"][0].update(start=1))
        with self.assertRaisesRegex(ValueError, "range"):
            self.load_chunked()

    def test_chunk_symlink_and_coherently_pinned_wrong_ordinal(self):
        self.chunk_all()
        chunk_path = self.root / "chunk-index-0-0-fixed"
        chunk = json.loads(chunk_path.read_bytes())
        chunk["blocks"][0]["ordinal"] = 1
        raw = encoded(chunk)
        chunk_path.write_bytes(raw)
        self.rewrite(
            "index-0-0-fixed",
            lambda x: x["chunks"][0].update(sha256=hashlib.sha256(raw).hexdigest()),
        )
        sink = Mock()
        with self.assertRaisesRegex(ValueError, "block pin"):
            self.load_chunked(stream_sink=sink)
        sink.assert_not_called()
        chunk_path.unlink()
        chunk_path.symlink_to("index-0-0-fixed")
        with self.assertRaises((ValueError, OSError)):
            self.load_chunked(stream_sink=sink)
        sink.assert_not_called()

    def test_later_chunk_cannot_alias_earlier_payload(self):
        self.chunk_all()
        # The late chunk is pinned coherently to bytes at an earlier payload path.
        late = self.root / "chunk-index-1-5-candidate"
        body = late.read_bytes()
        earlier = self.root / "block-0-0-fixed"
        earlier.write_bytes(body)
        self.rewrite(
            "index-1-5-candidate",
            lambda x: x["chunks"][0].update(path="block-0-0-fixed"),
        )
        with self.assertRaisesRegex(ValueError, "chunk path reused"):
            self.load_chunked()

    def test_disk_uniqueness_matches_legacy_and_strict_policies(self):
        scratch = dict(directory=str(self.root), max_bytes=1048576)
        with native_index_store.open_store(scratch) as store:
            first = dict(ordinal=0, path="same", sha256="1" * 64)
            store.add_block(("a",), first, False)
            store.add_block(("a",), dict(first, ordinal=1), False)
            with self.assertRaisesRegex(ValueError, "path reused"):
                store.add_block(("a",), dict(first, ordinal=2), True)
            with self.assertRaisesRegex(ValueError, "path reused"):
                store.add_block(("b",), first, False)
            with self.assertRaisesRegex(ValueError, "digest reused"):
                store.add_block(("b",), dict(first, path="different"), False)
            with self.assertRaisesRegex(ValueError, "chunk path reused"):
                store.add_chunk("same", "2" * 64)
        self.assertFalse(list(self.root.glob("sched-index-*")))

    def test_disk_file_stays_within_page_budget(self):
        self.chunk_all()
        scratch = dict(directory=str(self.root), max_bytes=1024 * 1024 + 17)
        observed = []

        def sink(meta, data):
            dirs = list(self.root.glob("sched-index-*"))
            self.assertEqual(len(dirs), 1)
            paths = list(dirs[0].iterdir())
            self.assertEqual([p.name for p in paths], ["index.sqlite"])
            observed.append(paths[0].stat().st_size)

        self.load_chunked(disk_scratch=scratch, stream_sink=sink)
        self.assertTrue(observed)
        self.assertTrue(all(size <= scratch["max_bytes"] for size in observed))
        self.assertFalse(list(self.root.glob("sched-index-*")))

    def test_disk_mode_requires_stream_and_cleans_up_on_sink_failure(self):
        self.chunk_all()
        scratch = dict(directory=str(self.root), max_bytes=1024 * 1024)
        with self.assertRaisesRegex(ValueError, "requires chunked streaming"):
            self.load_chunked(disk_scratch=scratch)
        with self.assertRaisesRegex(RuntimeError, "sink failed"):
            self.load_chunked(
                disk_scratch=scratch,
                stream_sink=Mock(side_effect=RuntimeError("sink failed")),
            )
        self.assertFalse(list(self.root.glob("sched-index-*")))
        path = self.root / "chunk-index-1-5-candidate"
        path.write_bytes(b"corrupt")
        with self.assertRaises(ValueError):
            self.load_chunked(disk_scratch=scratch, stream_sink=Mock())
        self.assertFalse(list(self.root.glob("sched-index-*")))

    def test_disk_mode_rejects_late_chunk_payload_alias(self):
        self.chunk_all()
        body = (self.root / "chunk-index-1-5-candidate").read_bytes()
        (self.root / "block-0-0-fixed").write_bytes(body)
        self.rewrite(
            "index-1-5-candidate",
            lambda x: x["chunks"][0].update(path="block-0-0-fixed"),
        )
        sink = Mock()
        with self.assertRaisesRegex(ValueError, "chunk path reused"):
            self.load_chunked(
                disk_scratch=dict(directory=str(self.root), max_bytes=1048576),
                stream_sink=sink,
            )
        sink.assert_not_called()
        self.assertFalse(list(self.root.glob("sched-index-*")))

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
