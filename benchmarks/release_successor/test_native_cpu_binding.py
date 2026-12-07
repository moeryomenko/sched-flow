import copy
import json
import unittest
from unittest.mock import patch

import cpu_arm
import cpu_input
import native_block_input
import native_cpu_binding
import native_evidence
import native_geometry
import request
from test_authority import encoded, digest
from test_cpu_arm import CPU, Blocks, fixture
from test_evidence_acceptance import SigningFixture
from test_native_evidence import NativeEvidenceTest


class SignedCpuTest(SigningFixture, unittest.TestCase):
    resign_descriptor = NativeEvidenceTest.resign_descriptor

    def make(self, family):
        plan, limits, ledger_pins, pins, captures, budget, controls, contrast = fixture(
            family
        )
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
            objective="diagnostic-prefetch",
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
                            native_cpu_binding.project(plan, b, None, CPU)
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
            limits=limits,
            cpu_adapter=CPU,
            cpu_ledger_pins={key: ledger_pins},
        )
        self.resign_descriptor(binding)
        return (
            binding,
            plan,
            limits,
            ledger_pins,
            pins,
            captures,
            budget,
            controls,
            contrast,
        )

    def test_signed_metadata_and_frozen_assembly(self):
        for family in ("chase", "mixed", "affine-chase"):
            with self.subTest(family=family):
                (
                    binding,
                    plan,
                    limits,
                    ledger_pins,
                    pins,
                    captures,
                    budget,
                    controls,
                    contrast,
                ) = self.make(family)
                result = native_evidence.validate(**binding)
                self.assertEqual(result["plans"], [plan])
                with patch.object(
                    cpu_input, "inspect", return_value={"status": "captured"}
                ) as audit:
                    report = native_cpu_binding.assemble(
                        plan,
                        limits,
                        ledger_pins,
                        pins,
                        captures,
                        budget,
                        adapter=CPU,
                        native_blocks=Blocks(),
                        expected_controls=controls,
                        expected_contrast=contrast,
                    )
                self.assertEqual(len(report["slots"]), 6)
                self.assertEqual(audit.call_count, 12)
                with self.assertRaises(ValueError):
                    native_cpu_binding.assemble(
                        plan,
                        limits,
                        ledger_pins,
                        pins,
                        captures,
                        budget,
                        adapter=CPU,
                        native_blocks=Blocks(),
                        expected_controls=dict(controls, pause_ns=1),
                        expected_contrast=contrast,
                    )

    def test_missing_pins_inconsistent_controls_and_wrong_signed_projection(self):
        for family in ("chase", "mixed"):
            binding, plan, limits, ledger_pins, _, _, _, _, _ = self.make(family)
            with self.subTest(family=family):
                bad = dict(binding, cpu_ledger_pins={})
                with self.assertRaises(ValueError):
                    native_evidence.validate(**bad)
                corrupted = copy.deepcopy(ledger_pins)
                corrupted[0]["blocks"][0] = "0" * 64
                with self.assertRaises(ValueError):
                    native_cpu_binding.validate_pins(
                        [plan], {tuple(plan["cell"]): corrupted}
                    )
                bad_plan = copy.deepcopy(plan)
                bad_plan["slots"][1]["blocks"][0]["controls"]["pause_ns"] = 1
                with self.assertRaises(ValueError):
                    native_cpu_binding.controls(bad_plan, CPU)
                bad_plan = copy.deepcopy(plan)
                bad_plan["slots"][0]["blocks"][0]["contrast"]["candidate"][
                    "prefetch"
                ] = "demand"
                with self.assertRaises(ValueError):
                    native_cpu_binding.controls(bad_plan, CPU)
                # A bad signed plan is rejected before transport opens indexes or payloads.
                expected = [dict(phase=bad_plan["phase"], cell=bad_plan["cell"])]
                with patch(
                    "scoring.read_capture_snapshot", side_effect=AssertionError("read")
                ):
                    with self.assertRaises(ValueError):
                        native_block_input.load(
                            -1,
                            expected,
                            [dict(plan=bad_plan, indexes=[])],
                            {},
                            limits,
                            dict(index_bytes=10, block_bytes=10, total_bytes=10),
                            cpu_adapter=CPU,
                        )

    def test_aggregate_cycle_budget_precedes_graph_and_reads(self):
        _, plan, limits, _, _, _, _, _, _ = self.make("chase")
        plans = []
        for index in range(3):
            value = copy.deepcopy(plan)
            value["cell"][2] = f"load-{index}"
            for slot in value["slots"]:
                for block in slot["blocks"]:
                    block["controls"]["max_elements"] = 1 << 20
            plans.append(value)
        bomb = unittest.mock.Mock(side_effect=AssertionError("cycle generated"))
        adapter = dict(CPU, cycle_table=bomb)
        expected = [dict(phase=p["phase"], cell=p["cell"]) for p in plans]
        cells = [dict(plan=p, indexes=[]) for p in plans]
        with patch("scoring.read_capture_snapshot", side_effect=AssertionError("read")):
            with self.assertRaises(ValueError):
                native_block_input.load(
                    -1,
                    expected,
                    cells,
                    {},
                    limits,
                    dict(index_bytes=10, block_bytes=10, total_bytes=10),
                    cpu_adapter=adapter,
                )
        bomb.assert_not_called()
        with self.assertRaises(ValueError):
            native_cpu_binding.validate_work(plans, None, adapter)
        bomb.assert_not_called()

    def test_resolver_signed_cpu_closure(self):
        import os
        import test_native_role_resolver

        binding, plan, _, ledger_pins, _, captures, _, controls, contrast = self.make(
            "affine-chase"
        )
        descriptor = json.loads(binding["descriptor_bytes"][0])
        locators = []
        for slot, captured, attempt in zip(
            plan["slots"], captures, descriptor["attempts"], strict=True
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
            self, resolver, cpu_adapter=CPU, cpu_ledger_pins={self.key: ledger_pins}
        )
        import scoring
        import test_native_capacity
        import test_plan_binding

        frozen = test_native_capacity.frozen_fixture()
        frozen["case"] = plan["cell"][1]
        for frozen_slot in frozen["primary"]:
            frozen_slot["arm_descriptor"]["case"] = frozen["case"]
            frozen_slot["ledger_sha256"] = test_plan_binding.commitment(
                frozen_slot["arm_descriptor"]
            )
        test_plan_binding.score.validate_plan(frozen)
        events = []
        read = scoring.read_capture_snapshot

        def observe(fd, path, pin, limit):
            events.append(path)
            return read(fd, path, pin, limit)

        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaisesRegex(ValueError, "fixture or classes mismatch"):
                test_native_role_resolver.NativeRoleResolverTest.resolve(
                    self,
                    test_native_role_resolver.NativeRoleResolverTest.resolver(self),
                    cpu_adapter=CPU,
                    cpu_ledger_pins={self.key: ledger_pins},
                    capacity_gate=test_native_capacity.params(frozen, self.key),
                )
        self.assertTrue(events)
        self.assertFalse(
            any(path.endswith("-index") or path.endswith("-block") for path in events)
        )
        with patch.object(cpu_input, "inspect", return_value={"status": "captured"}):
            result = native_cpu_binding.assemble(
                plan,
                binding["limits"],
                ledger_pins,
                snapshots["cells"][0]["pins"],
                snapshots["cells"][0]["captures"],
                1000000,
                adapter=CPU,
                native_blocks=Blocks(),
                expected_controls=controls,
                expected_contrast=contrast,
            )
        self.assertEqual(len(result["slots"]), 6)

    def test_cpu_only_block_fields_rejected_for_foreign_family(self):
        import test_smt_arm

        plan, _, _, _, _, _ = test_smt_arm.data()
        block = copy.deepcopy(plan["slots"][0]["blocks"][0])
        block["contrast"] = {"mode": "fixed"}
        with self.assertRaises(ValueError):
            native_cpu_binding.project(plan, block, None, CPU)

    def test_control_relabel_does_not_change_effective_graph_identity(self):
        _, plan, _, _, _, _, _, _, _ = self.make("chase")
        first = plan["slots"][0]["blocks"][0]
        changed = copy.deepcopy(first)
        changed["controls"]["line_bytes"] = 128
        self.assertEqual(
            native_cpu_binding.project(plan, first, None, CPU),
            native_cpu_binding.project(plan, changed, None, CPU),
        )


if __name__ == "__main__":
    unittest.main()


class CpuLoadClosureTest(SignedCpuTest):
    def test_pinned_indexes_load_and_late_duplicate_fails_before_payload(self):
        import os
        import tempfile

        binding, plan, limits, _, _, captures, _, _, _ = self.make("chase")
        expected = [dict(phase=plan["phase"], cell=plan["cell"])]
        with tempfile.TemporaryDirectory() as directory:
            entries, pinmap = [], {}
            for slot, captured in zip(plan["slots"], captures, strict=True):
                arms = {}
                for arm in ("fixed", "candidate"):
                    stem = slot["id"] + "-" + arm
                    body = captured["arms"][arm][0]
                    with open(directory + "/" + stem + "-block", "wb") as stream:
                        stream.write(body)
                    index = dict(
                        format="successor-native-arm-block-index-v1",
                        phase=plan["phase"],
                        cell=plan["cell"],
                        slot=slot["id"],
                        coordinate=slot["coordinate"],
                        order=slot["order"],
                        arm=arm,
                        blocks=[
                            dict(ordinal=0, path=stem + "-block", sha256=digest(body))
                        ],
                    )
                    raw = encoded(index)
                    with open(directory + "/" + stem + "-index", "wb") as stream:
                        stream.write(raw)
                    arms[arm] = stem + "-index"
                    pinmap[(plan["phase"], *plan["cell"], slot["id"], arm)] = digest(
                        raw
                    )
                entries.append(
                    dict(
                        id=slot["id"],
                        coordinate=slot["coordinate"],
                        order=slot["order"],
                        arms=arms,
                    )
                )
            fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
            self.addCleanup(os.close, fd)
            args = (
                fd,
                expected,
                [dict(plan=plan, indexes=entries)],
                pinmap,
                limits,
                dict(index_bytes=100000, block_bytes=100000, total_bytes=1000000),
            )
            result = native_block_input.load(
                *args, distinct_blocks=True, cpu_adapter=CPU
            )
            self.assertEqual(len(result["cells"][0]["captures"]), 6)
            # Re-sign the last index to point to a prior block. Index metadata
            # must all be checked before opening any payload.
            last = entries[-1]["arms"]["candidate"]
            path = directory + "/" + last
            with open(path, "rb") as stream:
                value = json.load(stream)
            first = entries[0]["arms"]["fixed"].replace("-index", "-block")
            with open(directory + "/" + first, "rb") as stream:
                first_raw = stream.read()
            value["blocks"][0].update(path=first, sha256=digest(first_raw))
            raw = encoded(value)
            with open(path, "wb") as stream:
                stream.write(raw)
            pinmap[
                (plan["phase"], *plan["cell"], plan["slots"][-1]["id"], "candidate")
            ] = digest(raw)
            import scoring

            original = scoring.read_capture_snapshot
            paths = []

            def read(fd, path, *rest):
                paths.append(path)
                return original(fd, path, *rest)

            with patch("scoring.read_capture_snapshot", side_effect=read):
                with self.assertRaises(ValueError):
                    native_block_input.load(
                        *args, distinct_blocks=True, cpu_adapter=CPU
                    )
            self.assertTrue(paths)
            self.assertTrue(all(path.endswith("-index") for path in paths))
