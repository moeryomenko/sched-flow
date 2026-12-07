import json
import os
import runpy
import sys
import unittest
from unittest.mock import patch

import exact_ranks
import file_stream_ranks
import test_file_input_witness
import test_native_file_cancel_binding
import test_native_role_resolver
from test_evidence_acceptance import SigningFixture


class FileStreamRanksTest(SigningFixture, unittest.TestCase):
    make_family = test_native_file_cancel_binding.SignedFileCancelTest.make_family
    materialize = test_native_file_cancel_binding.SignedFileCancelTest.materialize
    resign_descriptor = (
        test_native_file_cancel_binding.SignedFileCancelTest.resign_descriptor
    )

    def run_stream(self, signed, sample, **changes):
        resolver = test_native_role_resolver.NativeRoleResolverTest.resolver(self)
        opts = dict(
            slot_id="s0",
            arm="fixed",
            native_blocks=test_file_input_witness.native_blocks,
            scratch_dir=self.root,
            max_samples=100,
            max_scratch_bytes=1600,
            max_working_bytes=exact_ranks.MIN_WORKING_BYTES,
            max_plan_bytes=100000,
            max_total_blocks=100,
        )
        opts.update(changes)

        class Proxy:
            def resolve_native_synthetic(_, **args):
                return file_stream_ranks.inspect(
                    resolver, args, signed["plan_bytes"][0], **opts
                )

        return test_native_role_resolver.NativeRoleResolverTest.resolve(
            self,
            Proxy(),
            file_adapter=signed["file_adapter"],
            io_ledger_pins=signed["io_ledger_pins"],
            io_bindings=signed["io_bindings"],
            bounds=dict(index_bytes=20000, block_bytes=100000, total_bytes=800000),
        )

    def test_signed_model_inclusive_cutoff_and_ambiguity(self):
        signed, sample = self.make_family("file")
        self.materialize(signed, sample)
        row = dict(arrival=10, submit=10, accept=11, terminal=100, outcome="completed")
        report = dict(status="captured")
        with patch.object(
            file_stream_ranks.file_input_witness, "inspect", return_value=report
        ), patch.object(
            test_file_input_witness.native_blocks, "normalize", return_value=[row]
        ):
            result = self.run_stream(signed, sample)
            self.assertEqual(result["distribution"]["n"], 1)
            self.assertEqual(result["distribution"]["max"], 100)
            row["accept"] = None
            result = self.run_stream(signed, sample)
            self.assertIsNone(result["distribution"])
            self.assertIn("ambiguous FILE acceptance or terminal", result["reasons"])
            row.update(accept=11, terminal=100)
            row.update(arrival=None, submit=None)
            result = self.run_stream(signed, sample)
            self.assertIsNone(result["distribution"])
            self.assertIn("unsubmitted offers", result["reasons"])
            row.update(arrival=10, submit=10)
            with self.assertRaisesRegex(ValueError, "scratch bound"):
                self.run_stream(signed, sample, max_samples=0)
            row.update(accept=11, terminal=101)
            result = self.run_stream(signed, sample)
            self.assertEqual(result["distribution"]["n"], 0)
            with self.assertRaises(ValueError):
                self.run_stream(signed, sample, max_samples=0, max_total_blocks=5)

    def test_bad_ledger_pin_and_changed_stream_ordinal(self):
        import native_block_input

        signed, sample = self.make_family("file")
        self.materialize(signed, sample)
        key = tuple(sample["plan"]["cell"])
        good = signed["io_ledger_pins"][key][0]["blocks"][0]
        signed["io_ledger_pins"][key][0]["blocks"][0] = "0" * 64
        with patch.object(file_stream_ranks.file_input_witness, "inspect") as audit:
            with self.assertRaises(ValueError):
                self.run_stream(signed, sample)
            audit.assert_not_called()
        signed["io_ledger_pins"][key][0]["blocks"][0] = good
        original = native_block_input.load

        def corrupt(*args, **kwargs):
            sink = kwargs["stream_sink"]
            kwargs["stream_sink"] = lambda metadata, payload: sink(
                dict(metadata, ordinal=metadata["ordinal"] + 1), payload
            )
            return original(*args, **kwargs)

        with patch.object(native_block_input, "load", side_effect=corrupt):
            with self.assertRaisesRegex(ValueError, "identity mismatch"):
                self.run_stream(signed, sample)

    def test_signed_trace_loss_and_incomplete_sink_veto(self):
        from test_authority import digest, encoded

        for change, reason in (
            (
                lambda raw: raw.update(trace_losses=1),
                "trace loss unavailable or nonzero",
            ),
            (lambda raw: raw.pop("trace_losses"), "trace loss unavailable or nonzero"),
            (
                lambda raw: raw["file_stages"][0].update(readback_verified=False),
                "incomplete FILE sink accounting",
            ),
        ):
            signed, sample = self.make_family("file")
            self.materialize(signed, sample)
            path = self.root / "s0-fixed-block"
            raw = json.loads(path.read_bytes())
            change(raw)
            capture = encoded(raw)
            path.write_bytes(capture)
            index_path = self.root / "s0-fixed-index"
            index = json.loads(index_path.read_bytes())
            index["blocks"][0]["sha256"] = digest(capture)
            index_bytes = encoded(index)
            index_path.write_bytes(index_bytes)
            descriptor = json.loads(signed["descriptor_bytes"][0])
            descriptor["attempts"][0]["fixed_index_sha256"] = digest(index_bytes)
            signed["descriptor_bytes"][0] = encoded(descriptor)
            self.resign_descriptor(signed)
            row = dict(
                arrival=10, submit=10, accept=11, terminal=100, outcome="completed"
            )
            with patch.object(
                file_stream_ranks.file_input_witness,
                "inspect",
                return_value={"status": "captured"},
            ), patch.object(
                test_file_input_witness.native_blocks, "normalize", return_value=[row]
            ):
                result = self.run_stream(signed, sample)
            self.assertIsNone(result["distribution"])
            self.assertIn(reason, result["reasons"])

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_FILE_WITNESS_BINARY"), "native FILE binary required"
    )
    def test_native_signed_stream_frozen_population(self):
        signed, sample = self.make_family("file", native=True)
        self.materialize(signed, sample)
        adapter = sample["adapter"]
        native_blocks = test_file_input_witness.native_blocks
        with patch.object(
            sys,
            "path",
            [str(test_file_input_witness.BENCH / "paired-score"), *sys.path],
        ):
            frozen_class = runpy.run_path(
                str(test_file_input_witness.BENCH / "paired-score" / "whole_arms.py")
            )["Distribution"]
        for arm in ("fixed", "candidate"):
            result = self.run_stream(signed, sample, arm=arm)
            raw = json.loads(sample["captures"][0]["arms"][arm][0])
            trace = sample["plan"]["slots"][0]["blocks"][0]["trace"]
            frozen = frozen_class()
            for offer, row in zip(
                trace["offers"],
                native_blocks.normalize("file", trace, raw),
                strict=True,
            ):
                if (
                    offer["offer_ns"] < trace["window_ns"]
                    and row["outcome"] == "completed"
                    and row["terminal"] is not None
                    and row["terminal"] <= trace["window_ns"]
                ):
                    frozen.append(row["terminal"] - offer["offer_ns"])
            if result["distribution"] is not None:
                observed = dict(result["distribution"])
                observed.pop("scope")
                self.assertEqual(observed, frozen.report())
            else:
                self.assertEqual(result["status"], "inconclusive")
        (self.root / "s5-candidate-block").write_bytes(b"corrupt")
        before = set(self.root.iterdir())
        with self.assertRaises(ValueError):
            self.run_stream(signed, sample)
        self.assertEqual(before, set(self.root.iterdir()))
