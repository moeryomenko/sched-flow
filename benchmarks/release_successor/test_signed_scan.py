import copy
import json
import os
import unittest
from unittest.mock import patch

import native_geometry
import native_evidence
import native_scan_binding
import request
import scan_matrix
import scoring
import test_native_evidence
import test_native_role_resolver
import test_scan_matrix
from test_authority import digest, encoded
from test_evidence_acceptance import SigningFixture


class SignedScanTest(SigningFixture, unittest.TestCase):
    make = test_native_evidence.NativeEvidenceTest.make
    resign_descriptor = test_native_evidence.NativeEvidenceTest.resign_descriptor
    resolver = test_native_role_resolver.NativeRoleResolverTest.resolver
    resolve = test_native_role_resolver.NativeRoleResolverTest.resolve

    def setUp(self):
        super().setUp()
        fixture = self.make()
        args = fixture["acceptance_args"]
        self.cell, self.limits, sample = test_scan_matrix.fixture()
        self.ledger = sample.bounds["ledger"]
        self.native_blocks = test_scan_matrix.test_scan_diagnostic.native_blocks
        plan = self.cell["plan"]
        key = tuple(plan["cell"])
        envelope = dict(
            format="successor-native-score-plan-v2",
            plan=plan,
            classes=["scan"],
            objective="diagnostic-scan",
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
                    classes=["scan"],
                    objective="diagnostic-scan",
                    evidence_format="successor-native-evidence-v1",
                ),
            )
        ]
        manifest_raw = encoded(manifest)
        args["phase_manifest_bytes"] = manifest_raw
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(manifest_raw)
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        plan_index = request.canonical(
            [dict(family=key[0], case=key[1], load=key[2], sha256=digest(plan_raw))]
        )
        original = json.loads(args["original_request_bytes"])
        original.update(
            manifest_sha256=digest(manifest_raw),
            score_plan_sha256=digest(plan_index),
            attempts=[],
        )
        attempts, locators = [], []
        for slot, capture in zip(plan["slots"], self.cell["captures"], strict=True):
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
                            native_scan_binding.project(plan, block, self.ledger)
                        )
                        for block in slot["blocks"]
                    ],
                    arms=(
                        ["fixed", "candidate"]
                        if slot["order"] == "fixed-first"
                        else ["candidate", "fixed"]
                    ),
                )
            )
            attempt = dict(
                slot_id=slot["id"], order=slot["order"], descriptor_sha256=slot_hash
            )
            paths = {}
            for arm in ("fixed", "candidate"):
                stem = slot["id"] + "-" + arm
                raw = capture["arms"][arm][0]
                (self.root / (stem + "-block")).write_bytes(raw)
                index = dict(
                    format="successor-native-arm-block-index-v1",
                    phase=plan["phase"],
                    cell=plan["cell"],
                    slot=slot["id"],
                    coordinate=slot["coordinate"],
                    order=slot["order"],
                    arm=arm,
                    blocks=[dict(ordinal=0, path=stem + "-block", sha256=digest(raw))],
                )
                index_raw = encoded(index)
                (self.root / (stem + "-index")).write_bytes(index_raw)
                paths[arm] = stem + "-index"
                attempt[arm + "_index_sha256"] = digest(index_raw)
            attempts.append(attempt)
            locators.append(
                dict(
                    id=slot["id"],
                    coordinate=slot["coordinate"],
                    order=slot["order"],
                    arms=paths,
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
        fixture.update(
            expected_cells=[key],
            plan_bytes=[plan_raw],
            plan_pins={key: digest(plan_raw)},
            plan_index_bytes=plan_index,
            descriptor_bytes=[encoded(descriptor)],
            limits=self.limits,
        )
        self.resign_descriptor(fixture)
        self.fixture, self.key, self.locators = fixture, key, locators
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)

    def scan_resolve(self, resolver, **options):
        args = dict(
            scan_ledger=self.ledger,
            scan_ledger_pins={self.key: self.cell["ledger_pins"]},
        )
        args.update(options)
        return self.resolve(resolver, **args)

    def test_signed_snapshots_feed_audited_scan_matrix(self):
        result = self.scan_resolve(self.resolver())
        cell = copy.deepcopy(self.cell)
        cell.update(result["cells"][0])
        expected = [dict(phase=cell["plan"]["phase"], cell=cell["plan"]["cell"])]
        result = scan_matrix.assemble(
            expected,
            [cell],
            self.limits,
            dict(bytes=2000000, smt_records=10000),
            ledger=self.ledger,
            pressure={},
            native_blocks=self.native_blocks,
            native_policy={},
        )
        arms = result["cells"][0]["slots"][0]["arms"]
        self.assertEqual(
            arms["fixed"][0]["replay"]["input_binding"], "producer-parsed-input-v1"
        )
        self.assertEqual(
            arms["candidate"][0]["replay"]["policy"]["admission"], "observe"
        )

    def test_scan_requires_independent_ledger_pins_before_block_reads(self):
        for pins in (
            None,
            {},
            {self.key: []},
            {self.key: copy.deepcopy(self.cell["ledger_pins"])},
        ):
            if pins and pins.get(self.key):
                pins[self.key][0]["blocks"][0] = "f" * 64
            paths = []
            read = scoring.read_capture_snapshot

            def observe(fd, path, pin, limit):
                paths.append(path)
                return read(fd, path, pin, limit)

            with self.subTest(pins=pins), patch.object(
                scoring, "read_capture_snapshot", side_effect=observe
            ):
                with self.assertRaises(ValueError):
                    self.scan_resolve(self.resolver(), scan_ledger_pins=pins)
                self.assertFalse(any(path.endswith("-block") for path in paths))

    def test_default_path_and_expired_signature_reject_before_block_reads(self):
        with self.assertRaises(ValueError):
            self.resolve(self.resolver())
        with self.assertRaises(ValueError):
            self.scan_resolve(self.resolver(), now_ns=20)

    def test_signed_mixed_scan_and_smt_metadata(self):
        scan = self.fixture
        smt = self.make()
        a, b = copy.deepcopy(scan["acceptance_args"]), smt["acceptance_args"]
        manifest = json.loads(a["phase_manifest_bytes"])
        manifest["cells"].extend(json.loads(b["phase_manifest_bytes"])["cells"])
        a["phase_manifest_bytes"] = encoded(manifest)
        trust = json.loads(a["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(a["phase_manifest_bytes"])
        a["trust_bytes"] = encoded(trust)
        a["expected_trust_sha256"] = digest(a["trust_bytes"])
        keys = scan["expected_cells"] + smt["expected_cells"]
        plans = scan["plan_bytes"] + smt["plan_bytes"]
        pins = scan["plan_pins"] | smt["plan_pins"]
        index = request.canonical(
            [dict(family=k[0], case=k[1], load=k[2], sha256=pins[k]) for k in keys]
        )
        original = json.loads(a["original_request_bytes"])
        original.update(
            manifest_sha256=digest(a["phase_manifest_bytes"]),
            score_plan_sha256=digest(index),
        )
        original["attempts"].extend(json.loads(b["original_request_bytes"])["attempts"])
        a["original_request_bytes"] = encoded(original)
        a["expected_original_request_sha256"] = digest(a["original_request_bytes"])
        descriptors = []
        for raw in scan["descriptor_bytes"] + smt["descriptor_bytes"]:
            descriptor = json.loads(raw)
            descriptor["manifest_sha256"] = digest(a["phase_manifest_bytes"])
            descriptors.append(encoded(descriptor))
        evidence_index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=digest(a["phase_manifest_bytes"]),
                entries=[
                    dict(path=f"descriptor-{i}", sha256=digest(raw))
                    for i, raw in enumerate(descriptors)
                ],
            )
        )
        acceptance = json.loads(a["acceptance_request_bytes"])
        acceptance.update(
            request_sha256=a["expected_original_request_sha256"],
            evidence_index_sha256=digest(evidence_index),
        )
        a["evidence_index_bytes"] = evidence_index
        self.resign(a, encoded(acceptance))
        result = native_evidence.validate(
            acceptance_args=a,
            expected_cells=keys,
            plan_bytes=plans,
            plan_pins=pins,
            plan_index_bytes=index,
            descriptor_bytes=descriptors,
            limits=self.limits,
            scan_ledger=self.ledger,
            scan_ledger_pins={self.key: self.cell["ledger_pins"]},
        )
        self.assertEqual(len(result["plans"]), 2)
        self.assertEqual(len(result["arm_index_pins"]), 24)

    def test_late_signed_index_failure_precedes_payload_reads(self):
        (self.root / "s5-candidate-index").write_bytes(b"corrupt")
        seen = []
        read = scoring.read_capture_snapshot

        def observe(fd, path, pin, limit):
            seen.append(path)
            return read(fd, path, pin, limit)

        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaises(ValueError):
                self.scan_resolve(self.resolver())
        self.assertTrue(any(path.endswith("-index") for path in seen))
        self.assertFalse(any(path.endswith("-block") for path in seen))

    def test_invalid_loader_budget_cannot_increase_resolver_budget(self):
        resolver = self.resolver()
        before = resolver._remaining
        with self.assertRaises(ValueError):
            self.scan_resolve(
                resolver,
                bounds=dict(index_bytes=20000, block_bytes=10000, total_bytes=-1),
            )
        self.assertLessEqual(resolver._remaining, before)
