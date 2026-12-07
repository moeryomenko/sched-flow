import json
import os
import unittest
from unittest.mock import patch

import role_resolution
import scoring
from test_authority import encoded, digest
import test_native_evidence
from test_evidence_acceptance import SigningFixture
from test_smt_arm import data


class NativeRoleResolverTest(SigningFixture, unittest.TestCase):
    make = test_native_evidence.NativeEvidenceTest.make
    resign_descriptor = test_native_evidence.NativeEvidenceTest.resign_descriptor

    def setUp(self):
        super().setUp()
        fixture = self.make()
        args = fixture["acceptance_args"]
        key = fixture["expected_cells"][0]
        plan, _, _, _, captures, _ = data()
        envelope = dict(format="successor-native-score-plan-v2", plan=plan,
                        classes=sorted(plan["geometry"]["offers_per_block"]),
                        objective="diagnostic-scalar-schedule",
                        evidence_format="successor-native-evidence-v1")
        raw_plan = encoded(envelope)
        fixture["plan_bytes"] = [raw_plan]
        fixture["plan_pins"] = {key: digest(raw_plan)}
        manifest = json.loads(args["phase_manifest_bytes"])
        manifest["cells"][0].update(score_plan_sha256=digest(raw_plan),
            native_contract=dict(format="successor-native-cell-contract-v1", plan=plan,
                classes=envelope["classes"], objective=envelope["objective"],
                evidence_format=envelope["evidence_format"]))
        args["phase_manifest_bytes"] = encoded(manifest)
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(args["phase_manifest_bytes"])
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        plan_index = [dict(family=key[0], case=key[1], load=key[2], sha256=digest(raw_plan))]
        import request
        fixture["plan_index_bytes"] = request.canonical(plan_index)
        original = json.loads(args["original_request_bytes"])
        original.update(manifest_sha256=digest(args["phase_manifest_bytes"]),
                        score_plan_sha256=digest(fixture["plan_index_bytes"]))
        args["original_request_bytes"] = encoded(original)
        args["expected_original_request_sha256"] = digest(args["original_request_bytes"])
        descriptor = json.loads(fixture["descriptor_bytes"][0])
        descriptor.update(manifest_sha256=digest(args["phase_manifest_bytes"]),
                          score_plan_sha256=digest(raw_plan))
        locators = []
        for slot, capture, attempt in zip(plan["slots"], captures, descriptor["attempts"]):
            arms = {}
            for arm in ("fixed", "candidate"):
                stem = slot["id"] + "-" + arm
                block = capture["arms"][arm][0]
                (self.root / (stem + "-block")).write_bytes(block)
                index = dict(format="successor-native-arm-block-index-v1", phase=plan["phase"],
                    cell=plan["cell"], slot=slot["id"], coordinate=slot["coordinate"],
                    order=slot["order"], arm=arm,
                    blocks=[dict(ordinal=0, path=stem + "-block", sha256=digest(block))])
                raw = encoded(index)
                (self.root / (stem + "-index")).write_bytes(raw)
                arms[arm] = stem + "-index"
                attempt[arm + "_index_sha256"] = digest(raw)
            locators.append(dict(id=slot["id"], coordinate=slot["coordinate"],
                                 order=slot["order"], arms=arms))
        fixture["descriptor_bytes"] = [encoded(descriptor)]
        self.resign_descriptor(fixture)
        self.fixture, self.key, self.locators = fixture, key, locators
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)

    def resolver(self, extra=False):
        f, args, key = self.fixture, self.fixture["acceptance_args"], self.key
        objects = [("request", args["original_request_bytes"]),
            ("phase-manifest", args["phase_manifest_bytes"]),
            ("evidence-index", args["evidence_index_bytes"]),
            ("score-plan-index", f["plan_index_bytes"]),
            ("evidence-acceptance-request", args["acceptance_request_bytes"]),
            ("evidence-owner-decision", args["owner_bytes"]),
            ("evidence-custodian-decision", args["custodian_bytes"]),
            (role_resolution.cell_role("score-plan", *key), f["plan_bytes"][0]),
            (role_resolution.cell_role("evidence", *key), f["descriptor_bytes"][0])]
        if extra:
            objects.append(("reservation", b"extra"))
        entries = []
        for n, (role, raw) in enumerate(objects):
            path = "object-" + str(n)
            if role.startswith("evidence/"):
                (self.root / "descriptor").write_bytes(raw)
            (self.root / path).write_bytes(raw)
            entries.append(dict(role=role, path=path, sha256=digest(raw)))
        return role_resolution.RoleResolver(self.fd, encoded(dict(format="release-inputs-v3", objects=entries)),
            max_map_bytes=50000, max_file_bytes=100000, max_total_bytes=1000000)

    def resolve(self, resolver, **overrides):
        f, a = self.fixture, self.fixture["acceptance_args"]
        args = dict(trust_bytes=a["trust_bytes"], expected_trust_sha256=a["expected_trust_sha256"],
            expected_phase="calibration", now_ns=10,
            expected_original_request_sha256=a["expected_original_request_sha256"],
            expected_cells=f["expected_cells"], plan_pins=f["plan_pins"],
            index_locators={self.key: self.locators}, limits=f["limits"],
            bounds=dict(index_bytes=20000, block_bytes=10000, total_bytes=500000))
        args.update(overrides)
        return resolver.resolve_native_synthetic(**args)

    def test_signed_native_load(self):
        result = self.resolve(self.resolver())
        self.assertEqual(len(result["cells"][0]["captures"]), 6)

    def test_rejects_bad_pins_extra_roles_and_escaping_locator(self):
        with self.assertRaises(ValueError):
            self.resolve(self.resolver(extra=True))
        with self.assertRaises(ValueError):
            self.resolve(self.resolver(), expected_original_request_sha256="f" * 64)
        with self.assertRaises(ValueError):
            self.resolve(self.resolver(), plan_pins={self.key: "f" * 64})
        self.locators[0]["arms"]["fixed"] = "../escape"
        with self.assertRaises(ValueError):
            self.resolve(self.resolver())

    def test_corrupt_late_index_fails_before_raw_block_read(self):
        (self.root / "s5-candidate-index").write_bytes(b"corrupt")
        seen = []
        read = scoring.read_capture_snapshot
        def observe(fd, path, pin, limit):
            seen.append(path)
            return read(fd, path, pin, limit)
        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaises(ValueError):
                self.resolve(self.resolver())
        self.assertTrue(any(path.endswith("-index") for path in seen))
        self.assertFalse(any(path.endswith("-block") for path in seen))

    def test_expired_decisions_and_insufficient_budget_fail(self):
        with self.assertRaises(ValueError):
            self.resolve(self.resolver(), now_ns=20)
        with self.assertRaises(ValueError):
            self.resolve(self.resolver(), bounds=dict(index_bytes=20000,
                block_bytes=10000, total_bytes=1))

    def test_rejects_descriptor_index_path_mismatch(self):
        resolver = self.resolver()
        (self.root / "descriptor").write_bytes(b"not the signed descriptor")
        with self.assertRaises(ValueError):
            self.resolve(resolver)

    def test_v1_plan_rejected_before_block_reads(self):
        fixture = self.fixture
        envelope = json.loads(fixture["plan_bytes"][0])
        envelope["format"] = "successor-native-score-plan-v1"
        raw = encoded(envelope)
        fixture["plan_bytes"][0] = raw
        fixture["plan_pins"][self.key] = digest(raw)
        resolver = self.resolver()
        seen = []
        read = scoring.read_capture_snapshot
        def observe(fd, path, pin, limit):
            seen.append(path)
            return read(fd, path, pin, limit)
        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaises(ValueError):
                self.resolve(resolver)
        self.assertFalse(any(path.endswith("-block") for path in seen))

    def test_role_snapshot_failure_spends_reservation_and_success_spends_bytes(self):
        resolver = self.resolver()
        entry = resolver._entries["request"]
        original = (self.root / entry[1]).read_bytes()
        before = resolver._remaining
        self.assertEqual(resolver.read("request", entry[0]), original)
        self.assertEqual(resolver._remaining, before - len(original))
        (self.root / entry[1]).write_bytes(b"corrupt")
        for _ in range(2):
            before = resolver._remaining
            with self.assertRaises(ValueError):
                resolver.read("request", entry[0])
            self.assertEqual(resolver._remaining, before - resolver._max_file)
        resolver._remaining = 0
        with patch.object(scoring, "read_capture_snapshot") as read:
            with self.assertRaisesRegex(ValueError, "budget exhausted"):
                resolver.read("request", entry[0])
            read.assert_not_called()

    def test_indexed_descriptor_failure_spends_reservation_on_retry(self):
        resolver = self.resolver()
        (self.root / "descriptor").write_bytes(b"corrupt")
        for _ in range(2):
            before = resolver._remaining
            with self.assertRaises(ValueError):
                self.resolve(resolver)
            self.assertGreaterEqual(before - resolver._remaining, resolver._max_file)
