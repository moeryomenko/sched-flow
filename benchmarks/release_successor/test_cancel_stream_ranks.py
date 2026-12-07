import os
import types
import unittest
from unittest.mock import patch

import cancel_observed_ranks
import cancel_stream_ranks
import exact_ranks
import test_cancel_observed_ranks

native_blocks = test_cancel_observed_ranks.native_blocks
import test_native_file_cancel_binding
import test_native_role_resolver


class StreamedCancelTest(test_native_file_cancel_binding.SignedFileCancelTest):
    def run_stream(self, signed, sample, **changes):
        resolver = test_native_role_resolver.NativeRoleResolverTest.resolver(self)
        opts = dict(
            slot_id="s0",
            arm="fixed",
            phase="idle",
            native_policy=sample["native_policy"],
            native_blocks=native_blocks,
            scratch_dir=self.root,
            max_samples=1000,
            max_scratch_bytes=16000,
            max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
            max_plan_bytes=100000,
        )
        opts.update(changes)

        class Proxy:
            def resolve_native_synthetic(_, **args):
                return cancel_stream_ranks.inspect(
                    resolver, args, signed["plan_bytes"][0], **opts
                )

        return test_native_role_resolver.NativeRoleResolverTest.resolve(
            self,
            Proxy(),
            file_adapter=signed["file_adapter"],
            cancel_pressure=signed["cancel_pressure"],
            io_ledger_pins=signed["io_ledger_pins"],
            io_bindings=signed["io_bindings"],
            bounds=dict(index_bytes=20000, block_bytes=100000, total_bytes=800000),
        )

    def compare(self, native=False):
        signed, sample = self.make_family("cancel", native=native)
        self.materialize(signed, sample)
        streamed = self.run_stream(signed, sample)
        snapshots = self.resolve(signed, sample)
        slot = sample["plan"]["slots"][0]
        capture = snapshots["cells"][0]["captures"][0]["arms"]["fixed"][0]
        wire = test_native_file_cancel_binding.test_cancel_pairs.cancel_pairs._wire(
            slot["blocks"][0]["trace"], sample["pressure"]
        )
        from test_authority import digest

        expected = cancel_observed_ranks.inspect(
            [dict(ordinal=0, wire_sha256=digest(wire), capture_sha256=digest(capture))],
            [
                dict(
                    ordinal=0,
                    trace=slot["blocks"][0]["trace"],
                    wire=wire,
                    capture=capture,
                )
            ],
            slot_id="s0",
            arm="fixed",
            phase="idle",
            cutoff_ns=sample["plan"]["geometry"]["measurement_ns"],
            cpu=sample["controls"]["cpu"],
            budget=len(wire) + len(capture),
            pressure=sample["pressure"],
            native_policy=sample["native_policy"],
            native_blocks=native_blocks,
            scratch_dir=self.root,
            max_samples=1000,
            max_scratch_bytes=8000,
            max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
        )
        self.assertEqual(streamed, expected)
        with self.assertRaises(ValueError):
            self.run_stream(signed, sample, slot_id="missing")
        with self.assertRaises(ValueError):
            self.run_stream(signed, sample, max_plan_bytes=1)
        before = set(self.root.iterdir())
        with patch.object(
            cancel_stream_ranks.cancel_arm,
            "aggregate",
            side_effect=ValueError("audit failure"),
        ):
            with self.assertRaisesRegex(ValueError, "audit failure"):
                self.run_stream(signed, sample)
        self.assertEqual(before, set(self.root.iterdir()))

    def test_module_adapter_and_late_failure_cleanup(self):
        signed, sample = self.make_family("cancel")
        self.materialize(signed, sample)
        module = types.ModuleType("test_pressure")
        module.__dict__.update(signed["cancel_pressure"])
        signed["cancel_pressure"] = module
        self.assertEqual(self.run_stream(signed, sample)["status"], "inconclusive")
        original = cancel_stream_ranks.cancel_arm.aggregate
        calls = 0

        def fail_late(*args, **kwargs):
            nonlocal calls
            calls += 1
            if calls == 12:
                raise ValueError("late audit failure")
            return original(*args, **kwargs)

        before = set(self.root.iterdir())
        with patch.object(
            cancel_stream_ranks.cancel_arm, "aggregate", side_effect=fail_late
        ):
            with self.assertRaisesRegex(ValueError, "late audit failure"):
                self.run_stream(signed, sample)
        self.assertEqual(calls, 12)
        self.assertEqual(before, set(self.root.iterdir()))

    def test_signed_model_matches_frozen_population(self):
        self.compare()

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"),
        "native cancellation binary required",
    )
    def test_signed_native_matches_frozen_population(self):
        self.compare(native=True)
