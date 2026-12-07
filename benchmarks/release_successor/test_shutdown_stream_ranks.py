import copy
import hashlib
import json
import os
import tempfile
import unittest
from collections import Counter
from unittest.mock import patch

import exact_ranks
import shutdown_lifecycle_ranks
import shutdown_stream_ranks
import test_native_role_resolver
import test_pressure_arm
import test_shutdown_lifecycle_ranks


class ShutdownStreamTest(unittest.TestCase):
    def fixture(self, native=False):
        if native:
            test_shutdown_lifecycle_ranks.ShutdownLifecycleTest.setUpClass()
            sample = test_shutdown_lifecycle_ranks.ShutdownLifecycleTest.args
            pressure = test_shutdown_lifecycle_ranks.ShutdownLifecycleTest.pressure
        else:
            sample = test_pressure_arm.data("shutdown")
            pressure = None
        data = [sample[0], sample[1], sample[2], None, sample[3], sample[5]]
        f = test_native_role_resolver.NativeRoleResolverTest(methodName="runTest")
        with patch("test_native_evidence.data", return_value=data), patch(
            "test_native_role_resolver.data", return_value=data
        ):
            f.setUp()
        self.addCleanup(f.doCleanups)
        return f, sample, pressure

    def run_stream(
        self,
        f,
        sample,
        pressure,
        resolver_options=None,
        ledger_override=None,
        **overrides,
    ):
        resolver = f.resolver()
        ledger_pins = test_shutdown_lifecycle_ranks.ShutdownLifecycleTest().ledger_pins(
            sample
        )
        if ledger_override is not None:
            ledger_pins = ledger_override
        options = dict(
            slot_id="s0",
            arm="fixed",
            pressure=pressure,
            native_blocks=test_pressure_arm.native_blocks,
            native_policy=test_pressure_arm.native_policy,
            scratch_dir=f.root,
            max_samples=100,
            max_scratch_bytes=1600,
            max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
            max_plan_bytes=100000,
            max_total_blocks=100,
        )
        options.update(overrides)

        class Proxy:
            def resolve_native_synthetic(_, **args):
                return shutdown_stream_ranks.inspect(
                    resolver,
                    args,
                    f.fixture["plan_bytes"][0],
                    ledger_pins,
                    sample[5],
                    **options,
                )

        return f.resolve(
            Proxy(),
            bounds=dict(index_bytes=20000, block_bytes=100000, total_bytes=800000),
            **(resolver_options or {}),
        )

    def test_signed_closure_and_late_failure(self):
        f, sample, pressure = self.fixture()
        with patch.object(
            shutdown_lifecycle_ranks,
            "_observe",
            return_value=(17, set(), False, Counter(), Counter()),
        ):
            result = self.run_stream(f, sample, pressure)
            self.assertEqual(result["distribution"]["n"], 1)
            self.assertEqual(result["distribution"]["max"], 17)
            self.assertEqual(result["status"], "insufficient-population")
            (f.root / "s5-candidate-block").write_bytes(b"corrupt")
            before = set(f.root.iterdir())
            with self.assertRaises(ValueError):
                self.run_stream(f, sample, pressure)
            self.assertEqual(before, set(f.root.iterdir()))

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_native_signed_stream_matches_batch(self):
        f, sample, pressure = self.fixture(native=True)
        test = test_shutdown_lifecycle_ranks.ShutdownLifecycleTest()
        test.pressure = pressure
        for arm in ("fixed", "candidate"):
            actual = self.run_stream(f, sample, pressure, arm=arm)
            expected = test.inspect(sample, f.root, arm=arm)
            self.assertEqual(actual, expected)

    def test_wrong_ordinal_and_count_fail_closed(self):
        f, sample, pressure = self.fixture()
        with patch.object(
            shutdown_lifecycle_ranks,
            "_observe",
            return_value=(17, set(), False, Counter(), Counter()),
        ):
            with self.assertRaises(ValueError):
                self.run_stream(f, sample, pressure, max_total_blocks=5)
            bad_pins = (
                test_shutdown_lifecycle_ranks.ShutdownLifecycleTest().ledger_pins(
                    sample
                )
            )
            bad_pins[0]["blocks"][0] = "0" * 64
            with self.assertRaisesRegex(ValueError, "ledger pin"):
                self.run_stream(f, sample, pressure, ledger_override=bad_pins)
            with patch.object(
                shutdown_lifecycle_ranks,
                "_observe",
                side_effect=ValueError("audit failure"),
            ):
                with self.assertRaisesRegex(ValueError, "audit failure"):
                    self.run_stream(f, sample, pressure)

    def test_streamed_ordinal_mismatch_rejected(self):
        import native_block_input

        f, sample, pressure = self.fixture()
        original = native_block_input.load

        def corrupt_ordinal(*args, **kwargs):
            sink = kwargs["stream_sink"]

            def corrupt(metadata, payload):
                return sink(dict(metadata, ordinal=metadata["ordinal"] + 1), payload)

            kwargs["stream_sink"] = corrupt
            return original(*args, **kwargs)

        with patch.object(native_block_input, "load", side_effect=corrupt_ordinal):
            with self.assertRaisesRegex(ValueError, "identity mismatch"):
                self.run_stream(f, sample, pressure)

    def test_timeout_and_trace_loss_veto(self):
        for reasons, timeout, expected in (
            ({"shutdown timed out before quiescence"}, True, "hard-failure"),
            ({"trace loss unavailable or nonzero"}, False, "inconclusive"),
        ):
            f, sample, pressure = self.fixture()
            calls = 0

            def audited(*args, **kwargs):
                nonlocal calls
                calls += 1
                if calls == 1:
                    return (
                        None if timeout else 17,
                        reasons,
                        timeout,
                        Counter(),
                        Counter(),
                    )
                return 17, set(), False, Counter(), Counter()

            with patch.object(
                shutdown_lifecycle_ranks, "_observe", side_effect=audited
            ):
                result = self.run_stream(f, sample, pressure)
            self.assertEqual(calls, 12)
            self.assertEqual(result["status"], expected)
            self.assertIsNone(result["distribution"])
            self.assertEqual(result["reasons"], sorted(reasons))

    def chunked_disk_options(self, f):
        from test_authority import encoded, digest

        descriptor = json.loads(f.fixture["descriptor_bytes"][0])
        for attempt, slot in zip(descriptor["attempts"], f.locators, strict=True):
            for arm in ("fixed", "candidate"):
                path = f.root / slot["arms"][arm]
                index = json.loads(path.read_bytes())
                chunk = encoded(
                    dict(
                        format="successor-native-arm-block-chunk-v1",
                        start=0,
                        blocks=index.pop("blocks"),
                    )
                )
                name = path.name + "-chunk"
                (f.root / name).write_bytes(chunk)
                index.update(
                    format="successor-native-arm-block-index-v2",
                    chunks=[dict(start=0, count=1, path=name, sha256=digest(chunk))],
                )
                raw_index = encoded(index)
                path.write_bytes(raw_index)
                attempt[arm + "_index_sha256"] = digest(raw_index)
        f.fixture["descriptor_bytes"][0] = encoded(descriptor)
        f.resign_descriptor(f.fixture)
        options = dict(
            chunked_limits=dict(
                chunk_bytes=20000,
                max_chunks=100,
                max_records=100,
                max_metadata_bytes=100000,
            ),
            disk_scratch=dict(directory=str(f.root), max_bytes=1048576),
        )
        return options

    def test_signed_chunked_disk_path(self):
        f, sample, pressure = self.fixture()
        options = self.chunked_disk_options(f)
        with patch.object(
            shutdown_lifecycle_ranks,
            "_observe",
            return_value=(17, set(), False, Counter(), Counter()),
        ):
            result = self.run_stream(f, sample, pressure, resolver_options=options)
        self.assertEqual(result["distribution"]["n"], 1)
        self.assertFalse(list(f.root.glob("sched-index-*")))

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "native pressure binary required"
    )
    def test_native_signed_chunked_disk_matches_batch(self):
        f, sample, pressure = self.fixture(native=True)
        options = self.chunked_disk_options(f)
        test = test_shutdown_lifecycle_ranks.ShutdownLifecycleTest()
        test.pressure = pressure
        for arm in ("fixed", "candidate"):
            actual = self.run_stream(
                f, sample, pressure, resolver_options=options, arm=arm
            )
            expected = test.inspect(sample, f.root, arm=arm)
            self.assertEqual(actual, expected)
        self.assertFalse(list(f.root.glob("sched-index-*")))

    def test_synthetic_ten_thousand_observation_geometry(self):
        count = 10000
        slots = [
            dict(
                id=f"s{i}",
                coordinate=i,
                order="fixed-first" if i % 2 == 0 else "candidate-first",
                blocks=[{"trace": {}}] * count,
            )
            for i in range(6)
        ]
        plan = dict(
            phase="calibration",
            cell=["shutdown", "case", "nominal"],
            geometry=dict(blocks=count, placement=[4]),
            slots=slots,
        )
        raw_plan = json.dumps(
            dict(format="successor-native-score-plan-v2", plan=plan),
            separators=(",", ":"),
        ).encode()
        key = tuple(plan["cell"])
        args = dict(
            expected_cells=[key],
            plan_pins={key: hashlib.sha256(raw_plan).hexdigest()},
            expected_phase="calibration",
        )
        wire_pin = hashlib.sha256(b"wire").hexdigest()
        pins = [
            dict(
                id=s["id"],
                coordinate=s["coordinate"],
                order=s["order"],
                blocks=[wire_pin] * count,
            )
            for s in slots
        ]

        class ModelResolver:
            def resolve_native_synthetic(self, *, stream_sink, **unused):
                n = 0
                for slot in slots:
                    for arm in ("fixed", "candidate"):
                        for ordinal in range(count):
                            payload = str((slot["id"], arm, ordinal)).encode()
                            meta = dict(
                                phase="calibration",
                                cell=key,
                                slot_id=slot["id"],
                                coordinate=slot["coordinate"],
                                order=slot["order"],
                                arm=arm,
                                ordinal=ordinal,
                                sha256=hashlib.sha256(payload).hexdigest(),
                            )
                            stream_sink(meta, payload)
                            n += 1
                return dict(format="successor-native-stream-v1", blocks=n)

        with tempfile.TemporaryDirectory() as directory, patch(
            "shutdown_input.wire", return_value="wire"
        ), patch.object(
            shutdown_lifecycle_ranks,
            "_observe",
            return_value=(17, set(), False, Counter(), Counter()),
        ):
            result = shutdown_stream_ranks.inspect(
                ModelResolver(),
                args,
                raw_plan,
                pins,
                dict(cpu=4, policy_evidence_version=1, caller_affinity=[4]),
                slot_id="s0",
                arm="fixed",
                pressure=None,
                native_blocks=None,
                native_policy=None,
                scratch_dir=directory,
                max_samples=count,
                max_scratch_bytes=16 * count,
                max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
                max_plan_bytes=len(raw_plan),
                max_total_blocks=6 * count,
            )
        self.assertEqual(result["distribution"]["n"], count)
        self.assertEqual(result["distribution"]["p99"], 17)
