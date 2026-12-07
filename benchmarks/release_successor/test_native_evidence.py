import copy
import json
import unittest
from unittest.mock import patch

import native_evidence
import evidence_acceptance
import native_geometry
import native_matrix
import request
from test_authority import encoded, digest
from test_evidence_acceptance import SigningFixture
from test_smt_arm import data


class NativeEvidenceTest(SigningFixture, unittest.TestCase):
    def make(self, strict=True):
        args = self.inputs("calibration")
        plan, limits, _, _, _, _ = data()
        objective = "diagnostic-scalar-schedule"
        classes = sorted(plan["geometry"]["offers_per_block"])
        evidence_format = "successor-native-evidence-v1"
        envelope = (
            dict(
                format="successor-native-score-plan-v2",
                plan=plan,
                classes=classes,
                objective=objective,
                evidence_format=evidence_format,
            )
            if strict
            else dict(format="successor-native-score-plan-v1", plan=plan)
        )
        plan_raw = encoded(envelope)
        key = tuple(plan["cell"])
        manifest = json.loads(args["phase_manifest_bytes"])
        contract = dict(
            format="successor-native-cell-contract-v1",
            plan=copy.deepcopy(plan),
            classes=classes[:],
            objective=objective,
            evidence_format=evidence_format,
        )
        cell = dict(
            family=key[0], case=key[1], load=key[2], score_plan_sha256=digest(plan_raw)
        )
        if strict:
            cell["native_contract"] = contract
        manifest["cells"] = [cell]
        manifest_raw = encoded(manifest)
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(manifest_raw)
        args.update(phase_manifest_bytes=manifest_raw, trust_bytes=encoded(trust))
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        plan_index = request.canonical(
            [dict(family=key[0], case=key[1], load=key[2], sha256=digest(plan_raw))]
        )
        original = json.loads(args["original_request_bytes"])
        original["score_plan_sha256"] = digest(plan_index)
        original["manifest_sha256"] = digest(manifest_raw)
        original["attempts"] = []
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
                        native_geometry._digest(native_matrix._project(plan, b))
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
        result = dict(
            acceptance_args=args,
            expected_cells=[key],
            plan_bytes=[plan_raw],
            plan_pins={key: digest(plan_raw)},
            plan_index_bytes=plan_index,
            descriptor_bytes=[encoded(descriptor)],
            limits=limits,
        )
        self.resign_descriptor(result)
        return result

    def resign_descriptor(self, data):
        args = data["acceptance_args"]
        index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=digest(args["phase_manifest_bytes"]),
                entries=[
                    dict(path="descriptor", sha256=digest(data["descriptor_bytes"][0]))
                ],
            )
        )
        acceptance = json.loads(args["acceptance_request_bytes"])
        acceptance.update(
            request_sha256=args["expected_original_request_sha256"],
            evidence_index_sha256=digest(index),
        )
        args["evidence_index_bytes"] = index
        self.resign(args, encoded(acceptance))

    def resign_manifest(self, data, change):
        args = data["acceptance_args"]
        manifest = json.loads(args["phase_manifest_bytes"])
        change(manifest["cells"][0]["native_contract"])
        manifest_raw = encoded(manifest)
        args["phase_manifest_bytes"] = manifest_raw
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(manifest_raw)
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        original = json.loads(args["original_request_bytes"])
        original["manifest_sha256"] = digest(manifest_raw)
        original_raw = encoded(original)
        args["original_request_bytes"] = original_raw
        args["expected_original_request_sha256"] = digest(original_raw)
        descriptor = json.loads(data["descriptor_bytes"][0])
        descriptor["manifest_sha256"] = digest(manifest_raw)
        data["descriptor_bytes"][0] = encoded(descriptor)
        self.resign_descriptor(data)

    def test_dual_signed_contradictory_manifest_contracts_fail(self):
        for change in (
            lambda c: c["plan"]["geometry"].update(measurement_ns=1),
            lambda c: c["plan"]["slots"][0]["blocks"][0]["controls"].update(steps=77),
            lambda c: c.update(classes=["ves"]),
            lambda c: c.update(objective="different-objective"),
            lambda c: c.update(evidence_format="release-evidence-v3"),
            lambda c: c.update(format="other"),
        ):
            data = self.make()
            self.resign_manifest(data, change)
            args = data["acceptance_args"]
            evidence_acceptance.validate(
                **args, descriptor_sha256s=[digest(data["descriptor_bytes"][0])]
            )
            with self.subTest(change=change), self.assertRaisesRegex(
                ValueError, "manifest contract"
            ):
                native_evidence.validate(**data)

    def test_signed_legacy_native_v1_and_mixed_version_refusal(self):
        data = self.make(strict=False)
        self.assertEqual(len(native_evidence.validate(**data)["arm_index_pins"]), 12)
        args = data["acceptance_args"]
        manifest = json.loads(args["phase_manifest_bytes"])
        manifest["cells"][0]["native_contract"] = {
            "format": "successor-native-cell-contract-v1"
        }
        manifest_raw = encoded(manifest)
        args["phase_manifest_bytes"] = manifest_raw
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(manifest_raw)
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        original = json.loads(args["original_request_bytes"])
        original["manifest_sha256"] = digest(manifest_raw)
        raw = encoded(original)
        args.update(
            original_request_bytes=raw, expected_original_request_sha256=digest(raw)
        )
        descriptor = json.loads(data["descriptor_bytes"][0])
        descriptor["manifest_sha256"] = digest(manifest_raw)
        data["descriptor_bytes"][0] = encoded(descriptor)
        self.resign_descriptor(data)
        with self.assertRaisesRegex(ValueError, "mixed native metadata versions"):
            native_evidence.validate(**data)

    def test_signed_synthetic_binding(self):
        args = self.make()
        result = native_evidence.validate(**args)
        self.assertEqual(len(result["arm_index_pins"]), 12)
        self.assertEqual(result["plans"][0]["phase"], "calibration")

    def test_rejects_reendorsed_wrong_scope_missing_arm_and_order(self):
        for change in (
            lambda d: d.update(phase="held-out"),
            lambda d: d["attempts"][0].update(fixed_index_sha256=None),
            lambda d: d["attempts"].reverse(),
            lambda d: d.update(format="release-evidence-v3"),
        ):
            args = self.make()
            descriptor = json.loads(args["descriptor_bytes"][0])
            change(descriptor)
            args["descriptor_bytes"][0] = encoded(descriptor)
            self.resign_descriptor(args)
            with self.subTest(change=change), self.assertRaises(ValueError):
                native_evidence.validate(**args)

    def test_malformed_manifest_cell_raises_value_error(self):
        args = self.make()
        manifest = json.loads(args["acceptance_args"]["phase_manifest_bytes"])
        manifest["cells"] = [None]
        args["acceptance_args"]["phase_manifest_bytes"] = encoded(manifest)
        with patch("evidence_acceptance.validate"):
            with self.assertRaisesRegex(ValueError, "manifest cell"):
                native_evidence.validate(**args)

    def test_rejects_role_pin_and_signed_attempt_changes(self):
        args = self.make()
        key = args["expected_cells"][0]
        bad = copy.deepcopy(args)
        bad["plan_pins"][key] = "f" * 64
        with self.assertRaises(ValueError):
            native_evidence.validate(**bad)
        bad = copy.deepcopy(args)
        bad["acceptance_args"]["expected_mode"] = "real"
        with self.assertRaisesRegex(ValueError, "synthetic"):
            native_evidence.validate(**bad)
        bad = copy.deepcopy(args)
        bad["descriptor_bytes"][0] += b" "
        with self.assertRaises(ValueError):
            native_evidence.validate(**bad)
        bad = copy.deepcopy(args)
        original = json.loads(bad["acceptance_args"]["original_request_bytes"])
        original["attempts"][0]["effective_block_sha256"] = ["f" * 64]
        raw = encoded(original)
        bad["acceptance_args"].update(
            original_request_bytes=raw, expected_original_request_sha256=digest(raw)
        )
        self.resign_descriptor(bad)
        with self.assertRaisesRegex(ValueError, "attempt sequence"):
            native_evidence.validate(**bad)


if __name__ == "__main__":
    unittest.main()
