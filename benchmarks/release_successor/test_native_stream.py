import copy
import hashlib
import json
import unittest
from unittest.mock import patch

import native_block_input
import scoring
import smt_block
import smt_payload
import test_smt_arm
import test_native_block_input
import test_native_role_resolver


class NativeStreamTest(unittest.TestCase):
    def fixture(self):
        fixture = test_native_block_input.BlockInputTest(methodName="runTest")
        fixture.setUp()
        self.addCleanup(fixture.doCleanups)
        return fixture

    def signed_fixture(self):
        fixture = test_native_role_resolver.NativeRoleResolverTest(methodName="runTest")
        fixture.setUp()
        self.addCleanup(fixture.doCleanups)
        return fixture

    def test_all_indexes_precede_ordered_single_block_callbacks(self):
        f = self.fixture()
        expected = []
        for cell in f.matrix:
            plan = cell["plan"]
            for slot, captured in zip(plan["slots"], cell["captures"], strict=True):
                for arm in ("fixed", "candidate"):
                    for ordinal, data in enumerate(captured["arms"][arm]):
                        expected.append(
                            (
                                plan["phase"],
                                tuple(plan["cell"]),
                                slot["id"],
                                slot["coordinate"],
                                slot["order"],
                                arm,
                                ordinal,
                                hashlib.sha256(data).hexdigest(),
                            )
                        )
        seen, events = [], []
        read = scoring.read_capture_snapshot

        def observe(fd, path, pin, limit):
            events.append(path)
            return read(fd, path, pin, limit)

        def sink(meta, data):
            self.assertIs(type(data), bytes)
            self.assertEqual(hashlib.sha256(data).hexdigest(), meta["sha256"])
            seen.append(
                tuple(
                    meta[k]
                    for k in (
                        "phase",
                        "cell",
                        "slot_id",
                        "coordinate",
                        "order",
                        "arm",
                        "ordinal",
                        "sha256",
                    )
                )
            )

        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            result = native_block_input.load(
                f.fd, f.expected, f.cells, f.pins, f.limits, f.bounds, stream_sink=sink
            )
        self.assertEqual(seen, expected)
        first_block = next(
            i for i, path in enumerate(events) if path.startswith("block-")
        )
        self.assertEqual(first_block, len(expected))
        self.assertTrue(all(path.startswith("index-") for path in events[:first_block]))
        self.assertEqual(result["format"], "successor-native-stream-v1")
        self.assertEqual(result["blocks"], len(expected))
        self.assertNotIn("cells", result)
        legacy = f.load()
        self.assertEqual(legacy["format"], "successor-native-block-snapshots-v1")
        self.assertEqual(result["total_bytes"], legacy["total_bytes"])

    def test_multiple_block_ordinals_are_delivered_in_order(self):
        f = self.fixture()
        plan = f.cells[0]["plan"]
        plan["geometry"]["blocks"] = 2
        for slot in plan["slots"]:
            slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
        for name in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            f.limits[name] *= 2
        for i in range(6):
            for arm in ("fixed", "candidate"):

                def duplicate(index):
                    block = copy.deepcopy(index["blocks"][0])
                    block["ordinal"] = 1
                    index["blocks"].append(block)

                f.rewrite(f"index-0-{i}-{arm}", duplicate)
        plan_pins = {
            key: pin for key, pin in f.pins.items() if key[1:4] == tuple(plan["cell"])
        }
        seen = []
        result = native_block_input.load(
            f.fd,
            f.expected[:1],
            f.cells[:1],
            plan_pins,
            f.limits,
            f.bounds,
            stream_sink=lambda meta, data: seen.append(
                (meta["slot_id"], meta["arm"], meta["ordinal"])
            ),
        )
        self.assertEqual(result["blocks"], 24)
        self.assertEqual(
            seen[:4],
            [
                ("s0", "fixed", 0),
                ("s0", "fixed", 1),
                ("s0", "candidate", 0),
                ("s0", "candidate", 1),
            ],
        )

    def test_late_bad_index_has_no_callbacks_or_payload_reads(self):
        f = self.fixture()
        f.rewrite("index-1-5-candidate", lambda x: x.update(coordinate=0))
        events, read = [], scoring.read_capture_snapshot

        def observe(fd, path, pin, limit):
            events.append(path)
            return read(fd, path, pin, limit)

        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaises(ValueError):
                native_block_input.load(
                    f.fd,
                    f.expected,
                    f.cells,
                    f.pins,
                    f.limits,
                    f.bounds,
                    stream_sink=lambda meta, data: self.fail("unexpected payload"),
                )
        self.assertTrue(events)
        self.assertTrue(all(path.startswith("index-") for path in events))

    def test_late_payload_and_sink_failures_do_not_return_success(self):
        f = self.fixture()
        (f.root / "block-1-5-candidate").write_bytes(b"corrupt")
        seen = []
        with self.assertRaises(ValueError):
            native_block_input.load(
                f.fd,
                f.expected,
                f.cells,
                f.pins,
                f.limits,
                f.bounds,
                stream_sink=lambda meta, data: seen.append(meta),
            )
        self.assertEqual(len(seen), 23)
        calls = []

        def failing(meta, data):
            calls.append(meta)
            if len(calls) == 2:
                raise RuntimeError("sink failed")

        with self.assertRaisesRegex(RuntimeError, "sink failed"):
            native_block_input.load(
                f.fd,
                f.expected,
                f.cells,
                f.pins,
                f.limits,
                f.bounds,
                stream_sink=failing,
            )
        self.assertEqual(len(calls), 2)
        with self.assertRaisesRegex(ValueError, "return None"):
            native_block_input.load(
                f.fd,
                f.expected,
                f.cells,
                f.pins,
                f.limits,
                f.bounds,
                stream_sink=lambda meta, data: False,
            )

    def test_signed_resolver_stream_reentrant_sink_and_accounting(self):
        f = self.signed_fixture()
        ordinary = f.resolver()
        legacy = f.resolve(ordinary)
        remaining_without_callback = ordinary._remaining
        resolver = f.resolver()
        request_pin = f.fixture["acceptance_args"]["expected_original_request_sha256"]
        calls = []

        def sink(meta, data):
            calls.append(meta)
            if len(calls) == 1:
                resolver.read("request", request_pin)

        result = f.resolve(resolver, stream_sink=sink)
        self.assertEqual(result["format"], "successor-native-stream-v1")
        self.assertEqual(result["blocks"], 12)
        self.assertEqual(legacy["total_bytes"], result["total_bytes"])
        self.assertEqual(
            resolver._remaining,
            remaining_without_callback
            - len(f.fixture["acceptance_args"]["original_request_bytes"]),
        )

    def test_signed_stream_supports_one_block_at_a_time_smt_audit(self):
        f = self.signed_fixture()
        plan = json.loads(f.fixture["plan_bytes"][0])["plan"]
        contrast = test_smt_arm.data()[2]
        audited = []

        def sink(meta, data):
            slot = plan["slots"][meta["coordinate"]]
            self.assertEqual(slot["id"], meta["slot_id"])
            controls = copy.deepcopy(slot["blocks"][meta["ordinal"]]["controls"])
            controls["policy"] = contrast[meta["arm"]]
            replay = smt_block.verified_block(
                data, meta["sha256"], controls, (contrast[meta["arm"]],)
            )
            payload = smt_payload.verify(replay)
            audited.append(payload["checked"])

        result = f.resolve(f.resolver(), stream_sink=sink)
        self.assertEqual(result["blocks"], 12)
        self.assertEqual(audited, [1] * 12)

    def test_signed_resolver_sink_failure_keeps_budget_reservation(self):
        f = self.signed_fixture()
        resolver = f.resolver()
        start = resolver._remaining

        def sink(meta, data):
            raise RuntimeError("reject")

        with self.assertRaisesRegex(RuntimeError, "reject"):
            f.resolve(resolver, stream_sink=sink)
        self.assertGreaterEqual(start - resolver._remaining, 500000)
