import copy
import json
import os
import unittest
from unittest.mock import patch

import native_block_input
import native_evidence
import native_geometry
import native_tcp_binding
import request
import test_native_role_resolver
import test_tcp_arm
from test_authority import encoded, digest
from test_evidence_acceptance import SigningFixture
from test_native_evidence import NativeEvidenceTest


class SignedTcpTest(SigningFixture, unittest.TestCase):
    resign_descriptor = NativeEvidenceTest.resign_descriptor

    def make(self):
        sample = test_tcp_arm.fixture()
        plan = sample["plan"]
        controls, contrast = sample["controls"], sample["contrast"]
        for slot in plan["slots"]:
            for block in slot["blocks"]:
                block.update(
                    controls=copy.deepcopy(controls), contrast=copy.deepcopy(contrast)
                )
        args = self.inputs("calibration")
        key = tuple(plan["cell"])
        classes = sorted(plan["geometry"]["offers_per_block"])
        envelope = dict(
            format="successor-native-score-plan-v2",
            plan=plan,
            classes=classes,
            objective="diagnostic-tcp",
            evidence_format="successor-native-evidence-v1",
        )
        plan_raw = encoded(envelope)
        manifest = json.loads(args["phase_manifest_bytes"])
        manifest["cells"] = [
            dict(
                family=key[0],
                case=key[1],
                load=key[2],
                score_plan_sha256=digest(plan_raw),
                native_contract=dict(
                    format="successor-native-cell-contract-v1",
                    plan=plan,
                    classes=classes,
                    objective=envelope["objective"],
                    evidence_format=envelope["evidence_format"],
                ),
            )
        ]
        manifest_raw = encoded(manifest)
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(manifest_raw)
        args.update(phase_manifest_bytes=manifest_raw, trust_bytes=encoded(trust))
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        plan_index = request.canonical(
            [dict(family=key[0], case=key[1], load=key[2], sha256=digest(plan_raw))]
        )
        original = json.loads(args["original_request_bytes"])
        original.update(
            score_plan_sha256=digest(plan_index),
            manifest_sha256=digest(manifest_raw),
            attempts=[],
        )
        attempts = []
        for slot in plan["slots"]:
            slot_hash = request.sha(request.canonical(slot))
            original["attempts"].append(
                dict(
                    family=key[0],
                    case=key[1],
                    load=key[2],
                    slot_id=slot["id"],
                    order=slot["order"],
                    descriptor_sha256=slot_hash,
                    effective_block_sha256=[
                        native_geometry._digest(
                            native_tcp_binding.project(
                                plan, b, None, None, sample["adapter"]
                            )
                        )
                        for b in slot["blocks"]
                    ],
                    arms=(
                        ["fixed", "candidate"]
                        if slot["order"] == "fixed-first"
                        else ["candidate", "fixed"]
                    ),
                )
            )
            attempts.append(
                dict(
                    slot_id=slot["id"],
                    order=slot["order"],
                    descriptor_sha256=slot_hash,
                    fixed_index_sha256="1" * 64,
                    candidate_index_sha256="2" * 64,
                )
            )
        original_raw = encoded(original)
        args.update(
            original_request_bytes=original_raw,
            expected_original_request_sha256=digest(original_raw),
        )
        descriptor = dict(
            format="successor-native-evidence-v1",
            phase=plan["phase"],
            cell=list(key),
            score_plan_sha256=digest(plan_raw),
            manifest_sha256=digest(manifest_raw),
            attempts=attempts,
        )
        args.pop("descriptor_sha256s")
        binding = dict(
            acceptance_args=args,
            expected_cells=[key],
            plan_bytes=[plan_raw],
            plan_pins={key: digest(plan_raw)},
            plan_index_bytes=plan_index,
            descriptor_bytes=[encoded(descriptor)],
            limits=sample["limits"],
            tcp_adapter=sample["adapter"],
            tcp_ledger_pins={key: sample["ledger_pins"]},
        )
        self.resign_descriptor(binding)
        return binding, sample

    def test_signed_metadata_and_real_frozen_model(self):
        binding, s = self.make()
        self.assertEqual(native_evidence.validate(**binding)["plans"], [s["plan"]])
        report = native_tcp_binding.assemble(
            s["plan"],
            s["limits"],
            s["ledger_pins"],
            s["pins"],
            s["captures"],
            s["budget"],
            adapter=s["adapter"],
            native_blocks=s["native_blocks"],
            expected_controls=s["controls"],
            expected_contrast=s["contrast"],
        )
        self.assertEqual(len(report["slots"]), 6)
        self.assertEqual(report["slots"][0]["comparison"], "unavailable")
        with self.assertRaises(ValueError):
            native_tcp_binding.assemble(
                s["plan"],
                s["limits"],
                s["ledger_pins"],
                s["pins"],
                s["captures"],
                s["budget"],
                adapter=s["adapter"],
                native_blocks=s["native_blocks"],
                expected_controls=dict(cpu=5),
                expected_contrast=s["contrast"],
            )

    def test_pin_controls_and_work_reuse_fail_before_payload(self):
        binding, s = self.make()
        with self.assertRaises(ValueError):
            native_evidence.validate(**dict(binding, tcp_ledger_pins={}))
        bad = copy.deepcopy(s["ledger_pins"])
        bad[0]["blocks"][0] = "0" * 64
        with self.assertRaises(ValueError):
            native_tcp_binding.validate_pins(
                [s["plan"]], {tuple(s["plan"]["cell"]): bad}
            )
        for change in ("controls", "contrast", "reused"):
            plan = copy.deepcopy(s["plan"])
            if change == "controls":
                plan["slots"][1]["blocks"][0]["controls"]["cpu"] += 1
            if change == "contrast":
                plan["slots"][1]["blocks"][0]["contrast"]["candidate"] = "one-shot"
            if change == "reused":
                plan["slots"][1]["blocks"][0]["trace"]["seed"] = (
                    plan["slots"][0]["blocks"][0]["trace"]["seed"] + 256
                )
            expected = [dict(phase=plan["phase"], cell=plan["cell"])]
            with self.subTest(change=change), patch(
                "scoring.read_capture_snapshot",
                side_effect=AssertionError("payload read"),
            ):
                with self.assertRaises(ValueError):
                    native_block_input.load(
                        -1,
                        expected,
                        [dict(plan=plan, indexes=[])],
                        {},
                        s["limits"],
                        dict(index_bytes=10, block_bytes=10, total_bytes=10),
                        tcp_adapter=s["adapter"],
                    )

    def test_cpu_and_tcp_projection_coexist(self):
        import test_cpu_arm

        _, tcp = self.make()
        plan, _, _, _, _, _, controls, contrast = test_cpu_arm.fixture()
        for slot in plan["slots"]:
            for block in slot["blocks"]:
                block.update(
                    controls=copy.deepcopy(controls), contrast=copy.deepcopy(contrast)
                )
        plans = [plan, tcp["plan"]]
        native_tcp_binding.validate_work(plans, None, test_cpu_arm.CPU, tcp["adapter"])
        limits = dict(
            blocks=12,
            offers=48,
            duration_ns=20000000000,
            file_bytes=1200000,
            record_bytes=1200000,
            memory_bytes=1000000,
            scratch_bytes=1000000,
        )
        result = native_geometry.validate_matrix(
            plans,
            limits,
            lambda p, b: native_tcp_binding.project(
                p, b, None, test_cpu_arm.CPU, tcp["adapter"]
            ),
        )
        self.assertEqual(len(result), 2)

    def test_aggregate_frame_bound_precedes_projection(self):
        _, s = self.make()
        plan = copy.deepcopy(s["plan"])
        plan["slots"] *= 3
        plan["geometry"]["blocks"] = 229
        plan["geometry"]["offers_per_block"] = {"tcp": 64}
        with patch("tcp_arm._project", side_effect=AssertionError("projected")):
            with self.assertRaises(ValueError):
                native_tcp_binding.validate_work([plan], None, None, s["adapter"])

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_TCP_WITNESS_BINARY"), "requires native TCP binary"
    )
    def test_native_signed_plan_assembly(self):
        import subprocess

        binding, s = self.make()
        plan = s["plan"]
        cpu = min(os.sched_getaffinity(0))
        s["controls"]["cpu"] = cpu
        plan["geometry"].update(placement=[cpu], measurement_ns=50000000)
        for i, slot in enumerate(plan["slots"]):
            trace = s["adapter"]["generate"](
                "tcp",
                seed=29 + i,
                count=3,
                spacing_ns=1000000,
                window_ns=50000000,
                deadline_ns=15000000,
            )
            block = slot["blocks"][0]
            block.update(trace=trace, controls=dict(cpu=cpu))
            s["ledger_pins"][i]["blocks"][0] = digest(
                test_tcp_arm.tcp_arm._render(trace)
            )
            for arm, mode in s["contrast"].items():
                result = subprocess.run(
                    [
                        os.environ["SCHED_FLOW_TCP_WITNESS_BINARY"],
                        "tcp",
                        mode,
                        str(cpu),
                        "--input-witness",
                    ],
                    input=s["adapter"]["native_input"](trace),
                    text=True,
                    capture_output=True,
                    check=True,
                    timeout=15,
                )
                data = result.stdout.encode()
                s["captures"][i]["arms"][arm][0] = data
                s["pins"][i]["arms"][arm][0] = digest(data)
        report = native_tcp_binding.assemble(
            plan,
            s["limits"],
            s["ledger_pins"],
            s["pins"],
            s["captures"],
            s["budget"],
            adapter=s["adapter"],
            native_blocks=s["native_blocks"],
            expected_controls=s["controls"],
            expected_contrast=s["contrast"],
        )
        self.assertEqual(len(report["slots"]), 6)
        self.assertTrue(
            all(
                slot["comparison"] in ("unavailable", "not-scored")
                for slot in report["slots"]
            )
        )

    def test_resolver_signed_tcp_closure(self):
        binding, s = self.make()
        plan = s["plan"]
        descriptor = json.loads(binding["descriptor_bytes"][0])
        locators = []
        for slot, captured, attempt in zip(
            plan["slots"], s["captures"], descriptor["attempts"], strict=True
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
        binding["descriptor_bytes"] = [encoded(descriptor)]
        self.resign_descriptor(binding)
        self.fixture, self.key, self.locators = binding, tuple(plan["cell"]), locators
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)
        resolver = test_native_role_resolver.NativeRoleResolverTest.resolver(self)
        snapshots = test_native_role_resolver.NativeRoleResolverTest.resolve(
            self,
            resolver,
            tcp_adapter=s["adapter"],
            tcp_ledger_pins={self.key: s["ledger_pins"]},
        )
        report = native_tcp_binding.assemble(
            plan,
            s["limits"],
            s["ledger_pins"],
            snapshots["cells"][0]["pins"],
            snapshots["cells"][0]["captures"],
            s["budget"],
            adapter=s["adapter"],
            native_blocks=s["native_blocks"],
            expected_controls=s["controls"],
            expected_contrast=s["contrast"],
        )
        self.assertEqual(len(report["slots"]), 6)
        # Even a newly signed late index may not reuse another arm's capture.
        last_path = self.root / locators[-1]["arms"]["candidate"]
        late = json.loads(last_path.read_bytes())
        first_path = locators[0]["arms"]["fixed"].replace("-index", "-block")
        first = (self.root / first_path).read_bytes()
        late["blocks"][0].update(path=first_path, sha256=digest(first))
        raw = encoded(late)
        last_path.write_bytes(raw)
        descriptor["attempts"][-1]["candidate_index_sha256"] = digest(raw)
        binding["descriptor_bytes"] = [encoded(descriptor)]
        self.resign_descriptor(binding)
        resolver = test_native_role_resolver.NativeRoleResolverTest.resolver(self)
        import scoring

        original_read = scoring.read_capture_snapshot
        paths = []

        def read(fd, path, *args):
            paths.append(path)
            return original_read(fd, path, *args)

        with patch("scoring.read_capture_snapshot", side_effect=read):
            with self.assertRaises(ValueError):
                test_native_role_resolver.NativeRoleResolverTest.resolve(
                    self,
                    resolver,
                    tcp_adapter=s["adapter"],
                    tcp_ledger_pins={self.key: s["ledger_pins"]},
                )
        self.assertTrue(paths)
        self.assertTrue(any(path.endswith("-index") for path in paths))
        self.assertFalse(any(path.endswith("-block") for path in paths), paths)


if __name__ == "__main__":
    unittest.main()
