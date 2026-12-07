import copy
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import native_evidence
import native_file_cancel_binding as binding
import native_tcp_binding
import scoring
import test_cancel_pairs
import test_file_arm
import test_native_role_resolver
import test_native_tcp_binding
import test_tcp_arm
from test_authority import digest, encoded
from test_evidence_acceptance import SigningFixture
import test_native_evidence


class SignedFileCancelTest(SigningFixture, unittest.TestCase):
    resign_descriptor = test_native_evidence.NativeEvidenceTest.resign_descriptor

    def make_family(self, kind, native=False):
        sample = (
            test_file_arm.fixture() if kind == "file" else test_cancel_pairs.fixture()
        )
        if native:
            cpu = min(os.sched_getaffinity(0))
            sample["controls"]["cpu"] = cpu
            sample["plan"]["geometry"]["placement"] = [cpu]
            if kind == "file":
                sample["plan"]["geometry"]["measurement_ns"] = 50000000
            for i, slot in enumerate(sample["plan"]["slots"]):
                if kind == "file":
                    trace = sample["adapter"]["generate"](
                        "file",
                        seed=29 + i,
                        count=1,
                        spacing_ns=1000000,
                        window_ns=50000000,
                        deadline_ns=15000000,
                    )
                    slot["blocks"][0]["trace"] = trace
                    sample["ledger_pins"][i]["blocks"][0] = digest(
                        test_file_arm.file_arm._render(trace)
                    )
                else:
                    trace = slot["blocks"][0]["trace"]
                order = (
                    ("fixed", "candidate")
                    if slot["order"] == "fixed-first"
                    else ("candidate", "fixed")
                )
                for arm in order:
                    mode = sample["contrast"][arm]
                    if kind == "file":
                        command = [
                            os.environ["SCHED_FLOW_FILE_WITNESS_BINARY"],
                            "file",
                            mode,
                            str(cpu),
                            "--input-witness",
                        ]
                        wire = sample["adapter"]["native_input"](trace).encode()
                    else:
                        command = [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(cpu)]
                        if mode == "retirement-first":
                            command.append(mode)
                        wire = test_cancel_pairs.cancel_pairs._wire(
                            trace, sample["pressure"]
                        )
                    raw = subprocess.run(
                        command, input=wire, capture_output=True, timeout=15, check=True
                    ).stdout
                    sample["captures"][i]["arms"][arm][0] = raw
                    sample["pins"][i]["arms"][arm][0] = digest(raw)
        sample["adapter"] = sample["adapter"] if kind == "file" else sample["pressure"]

        def project(plan, block, scan, cpu, adapter):
            return binding.project(
                plan,
                block,
                None,
                None,
                None,
                adapter if kind == "file" else None,
                adapter if kind == "cancel" else None,
            )

        with patch.object(test_tcp_arm, "fixture", return_value=sample), patch.object(
            native_tcp_binding, "project", side_effect=project
        ):
            signed, sample = test_native_tcp_binding.SignedTcpTest.make(self)
        signed.pop("tcp_adapter")
        signed.pop("tcp_ledger_pins")
        key = tuple(sample["plan"]["cell"])
        signed.update(
            file_adapter=sample["adapter"] if kind == "file" else None,
            cancel_pressure=sample["adapter"] if kind == "cancel" else None,
            io_ledger_pins={key: sample["ledger_pins"]},
            io_bindings={
                key: dict(controls=sample["controls"], contrast=sample["contrast"])
            },
        )
        return signed, sample

    def materialize(self, signed, sample):
        plan = sample["plan"]
        descriptor = json.loads(signed["descriptor_bytes"][0])
        locators = []
        for slot, captured, attempt in zip(
            plan["slots"], sample["captures"], descriptor["attempts"], strict=True
        ):
            arms = {}
            for arm in ("fixed", "candidate"):
                stem = slot["id"] + "-" + arm
                body = captured["arms"][arm][0]
                (self.root / (stem + "-block")).write_bytes(body)
                index = dict(
                    format="successor-native-arm-block-index-v1",
                    phase=plan["phase"],
                    cell=plan["cell"],
                    slot=slot["id"],
                    coordinate=slot["coordinate"],
                    order=slot["order"],
                    arm=arm,
                    blocks=[dict(ordinal=0, path=stem + "-block", sha256=digest(body))],
                )
                raw = encoded(index)
                (self.root / (stem + "-index")).write_bytes(raw)
                arms[arm] = stem + "-index"
                attempt[arm + "_index_sha256"] = digest(raw)
            locators.append(
                dict(
                    id=slot["id"],
                    coordinate=slot["coordinate"],
                    order=slot["order"],
                    arms=arms,
                )
            )
        signed["descriptor_bytes"] = [encoded(descriptor)]
        self.resign_descriptor(signed)
        self.fixture, self.key, self.locators = signed, tuple(plan["cell"]), locators
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)
        return descriptor

    def resolve(self, signed, sample, **overrides):
        resolver = test_native_role_resolver.NativeRoleResolverTest.resolver(self)
        args = dict(
            file_adapter=signed["file_adapter"],
            cancel_pressure=signed["cancel_pressure"],
            io_ledger_pins=signed["io_ledger_pins"],
            io_bindings=signed["io_bindings"],
            bounds=dict(index_bytes=20000, block_bytes=100000, total_bytes=800000),
        )
        args.update(overrides)
        return test_native_role_resolver.NativeRoleResolverTest.resolve(
            self, resolver, **args
        )

    def test_signed_indexed_snapshots_to_family_audit(self):
        for kind in ("file", "cancel"):
            with self.subTest(kind=kind):
                signed, sample = self.make_family(kind)
                self.materialize(signed, sample)
                snapshots = self.resolve(signed, sample)
                report = binding.assemble(
                    sample["plan"],
                    sample["limits"],
                    sample["ledger_pins"],
                    snapshots["cells"][0]["pins"],
                    snapshots["cells"][0]["captures"],
                    sample["budget"],
                    file_adapter=signed["file_adapter"],
                    cancel_pressure=signed["cancel_pressure"],
                    native_blocks=sample.get("native_blocks"),
                    native_policy=sample.get("native_policy"),
                    expected_controls=sample["controls"],
                    expected_contrast=sample["contrast"],
                )
                self.assertEqual(len(report["slots"]), 6)
                self.assertIn(
                    report["slots"][0]["comparison"], ("unavailable", "inconclusive")
                )
                with self.assertRaises(ValueError):
                    binding.assemble(
                        sample["plan"],
                        sample["limits"],
                        sample["ledger_pins"],
                        snapshots["cells"][0]["pins"],
                        snapshots["cells"][0]["captures"],
                        sample["budget"],
                        file_adapter=signed["file_adapter"],
                        cancel_pressure=signed["cancel_pressure"],
                        native_blocks=sample.get("native_blocks"),
                        native_policy=sample.get("native_policy"),
                        expected_controls=dict(cpu=sample["controls"]["cpu"] + 1),
                        expected_contrast=sample["contrast"],
                    )

    def test_independent_bindings_and_late_index_fail_before_payload(self):
        for kind in ("file", "cancel"):
            signed, sample = self.make_family(kind)
            descriptor = self.materialize(signed, sample)
            wrong = {
                self.key: dict(
                    controls=dict(cpu=sample["controls"]["cpu"] + 1),
                    contrast=sample["contrast"],
                )
            }
            for option in (
                dict(io_bindings=wrong),
                dict(io_ledger_pins={}),
                dict(now_ns=20),
            ):
                paths = []
                read = scoring.read_capture_snapshot

                def observe(fd, path, *args):
                    paths.append(path)
                    return read(fd, path, *args)

                with self.subTest(kind=kind, option=option), patch.object(
                    scoring, "read_capture_snapshot", side_effect=observe
                ):
                    with self.assertRaises(ValueError):
                        self.resolve(signed, sample, **option)
                    self.assertFalse(any(path.endswith("-block") for path in paths))
            late_path = self.root / self.locators[-1]["arms"]["candidate"]
            late = json.loads(late_path.read_bytes())
            first = (self.root / "s0-fixed-block").read_bytes()
            late["blocks"][0].update(path="s0-fixed-block", sha256=digest(first))
            raw = encoded(late)
            late_path.write_bytes(raw)
            descriptor["attempts"][-1]["candidate_index_sha256"] = digest(raw)
            signed["descriptor_bytes"] = [encoded(descriptor)]
            self.resign_descriptor(signed)
            paths = []
            read = scoring.read_capture_snapshot

            def observe(fd, path, *args):
                paths.append(path)
                return read(fd, path, *args)

            with self.subTest(kind=kind, late=True), patch.object(
                scoring, "read_capture_snapshot", side_effect=observe
            ):
                with self.assertRaises(ValueError):
                    self.resolve(signed, sample)
                self.assertTrue(any(path.endswith("-index") for path in paths))
                self.assertFalse(any(path.endswith("-block") for path in paths))

    def test_missing_trusted_inputs_no_legacy_fallback(self):
        for kind in ("file", "cancel"):
            signed, sample = self.make_family(kind)
            self.assertEqual(len(native_evidence.validate(**signed)["plans"]), 1)
            missing = dict(signed)
            missing["file_adapter" if kind == "file" else "cancel_pressure"] = None
            with self.subTest(kind=kind), self.assertRaises(ValueError):
                native_evidence.validate(**missing)

    def test_mixed_family_projection_and_cancellation_shape_bound(self):
        file_signed, file_sample = self.make_family("file")
        cancel_signed, cancel_sample = self.make_family("cancel")
        plans = [file_sample["plan"], cancel_sample["plan"]]
        pins = file_signed["io_ledger_pins"] | cancel_signed["io_ledger_pins"]
        controls = file_signed["io_bindings"] | cancel_signed["io_bindings"]
        binding.validate_work(
            plans,
            None,
            None,
            None,
            file_signed["file_adapter"],
            cancel_signed["cancel_pressure"],
        )
        binding.validate_pins_and_controls(plans, pins, controls)
        with self.assertRaises(ValueError):
            binding.controls(file_sample["plan"], "unexpected")
        malformed = copy.deepcopy(cancel_sample["plan"])
        malformed["slots"][0]["blocks"].append(
            copy.deepcopy(malformed["slots"][0]["blocks"][0])
        )
        with patch.object(
            binding,
            "_block_controls",
            side_effect=AssertionError("unbounded traversal"),
        ):
            with self.assertRaisesRegex(ValueError, "geometry"):
                binding.validate_work(
                    [malformed],
                    None,
                    None,
                    None,
                    None,
                    cancel_signed["cancel_pressure"],
                )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_FILE_WITNESS_BINARY")
        and os.environ.get("SCHED_FLOW_PRESSURE_BINARY"),
        "native FILE and cancellation binaries required",
    )
    def test_native_signed_snapshots_to_family_audit(self):
        for kind in ("file", "cancel"):
            with self.subTest(kind=kind):
                signed, sample = self.make_family(kind, native=True)
                self.materialize(signed, sample)
                snapshots = self.resolve(signed, sample)
                report = binding.assemble(
                    sample["plan"],
                    sample["limits"],
                    sample["ledger_pins"],
                    snapshots["cells"][0]["pins"],
                    snapshots["cells"][0]["captures"],
                    sample["budget"],
                    file_adapter=signed["file_adapter"],
                    cancel_pressure=signed["cancel_pressure"],
                    native_blocks=sample.get("native_blocks"),
                    native_policy=sample.get("native_policy"),
                    expected_controls=sample["controls"],
                    expected_contrast=sample["contrast"],
                )
                self.assertEqual(len(report["slots"]), 6)
