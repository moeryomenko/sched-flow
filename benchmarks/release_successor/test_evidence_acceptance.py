import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

import evidence_acceptance
import role_resolution
from test_plan_binding import prepare, score
from test_whole_arm_score import fixture
from test_authority import encoded, digest


class SigningFixture:
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.keys = {}
        h = "a" * 64
        self.trust = dict(
            format="release-trust-v3",
            mode="synthetic",
            store_id="store",
            candidate_revision="b" * 40,
            candidate_tree="c" * 40,
            v2_manifest_sha256=h,
            v2_preflight_sha256=h,
            phase="calibration",
            phase_manifest_sha256=h,
            build_receipt_sha256=h,
            reservation_sha256=h,
        )
        for role in ("owner", "custodian"):
            private = self.root / role
            subprocess.run(
                [
                    "/usr/bin/openssl",
                    "genpkey",
                    "-algorithm",
                    "ED25519",
                    "-out",
                    str(private),
                ],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            public = subprocess.check_output(
                [
                    "/usr/bin/openssl",
                    "pkey",
                    "-in",
                    str(private),
                    "-pubout",
                    "-outform",
                    "DER",
                ]
            )[-32:]
            self.keys[role] = private
            self.trust[role + "_public_key"] = public.hex()
            self.trust[role + "_key_id"] = digest(public)

    def signed(self, role, request, store="store"):
        payload = dict(
            format="release-decision-payload-v3",
            decision_id=role,
            role=role,
            action="allow",
            phase="evidence-acceptance",
            request_sha256=digest(request),
            store_id=store,
            not_before_ns=10,
            expires_ns=20,
        )
        message, signature = self.root / "message", self.root / "signature"
        message.write_bytes(encoded(payload))
        subprocess.run(
            [
                "/usr/bin/openssl",
                "pkeyutl",
                "-sign",
                "-rawin",
                "-inkey",
                str(self.keys[role]),
                "-in",
                str(message),
                "-out",
                str(signature),
            ],
            check=True,
        )
        return encoded(
            dict(
                format="release-decision-v3",
                role=role,
                key_id=self.trust[role + "_key_id"],
                payload=payload,
                signature=signature.read_bytes().hex(),
            )
        )

    def inputs(self, phase):
        h = "a" * 64
        self.trust["phase"] = phase
        manifest = encoded(
            dict(
                format=(
                    "release-calibration-manifest-v3"
                    if phase == "calibration"
                    else "release-manifest-v3"
                ),
                candidate_revision=self.trust["candidate_revision"],
                candidate_tree=self.trust["candidate_tree"],
                v2_manifest_sha256=h,
                cells=[{}],
            )
        )
        self.trust["phase_manifest_sha256"] = digest(manifest)
        original = encoded(
            dict(
                format="release-request-v3",
                phase=phase,
                store_id="store",
                manifest_sha256=digest(manifest),
                build_receipt_sha256=h,
                reservation_sha256=h,
                cohort_commitment_sha256=h,
                score_plan_sha256=h,
                evidence_index_sha256=None,
                attempts=[],
            )
        )
        index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=digest(manifest),
                entries=[dict(path="descriptor", sha256=h)],
            )
        )
        acceptance = encoded(
            dict(
                format="release-evidence-acceptance-request-v3",
                request_sha256=digest(original),
                evidence_index_sha256=digest(index),
                store_id="store",
            )
        )
        trust = encoded(self.trust)
        return dict(
            trust_bytes=trust,
            expected_trust_sha256=digest(trust),
            expected_mode="synthetic",
            expected_phase=phase,
            now_ns=10,
            original_request_bytes=original,
            expected_original_request_sha256=digest(original),
            phase_manifest_bytes=manifest,
            acceptance_request_bytes=acceptance,
            owner_bytes=self.signed("owner", acceptance),
            custodian_bytes=self.signed("custodian", acceptance),
            evidence_index_bytes=index,
            descriptor_sha256s=[h],
        )

    def resign(self, args, acceptance):
        args.update(
            acceptance_request_bytes=acceptance,
            owner_bytes=self.signed("owner", acceptance),
            custodian_bytes=self.signed("custodian", acceptance),
        )


class EvidenceAcceptanceTests(SigningFixture, unittest.TestCase):
    def test_valid_both_phases_and_reuse(self):
        for phase in ("calibration", "held-out"):
            args = self.inputs(phase)
            self.assertIsNone(evidence_acceptance.validate(**args))
            self.assertIsNone(evidence_acceptance.validate(**args))

    def test_signed_mismatches_and_independent_pins(self):
        args = self.inputs("calibration")
        for key, value in (
            ("expected_phase", "held-out"),
            ("expected_original_request_sha256", "f" * 64),
            ("descriptor_sha256s", ["f" * 64]),
            ("now_ns", 20),
            ("phase_manifest_bytes", args["phase_manifest_bytes"] + b" "),
            ("evidence_index_bytes", args["evidence_index_bytes"] + b" "),
            ("owner_bytes", args["custodian_bytes"]),
        ):
            with self.subTest(key=key), self.assertRaises(ValueError):
                evidence_acceptance.validate(**dict(args, **{key: value}))
        for key in ("request_sha256", "evidence_index_sha256", "store_id"):
            changed = dict(args)
            acceptance = json.loads(args["acceptance_request_bytes"])
            acceptance[key] = "other" if key == "store_id" else "f" * 64
            self.resign(changed, encoded(acceptance))
            with self.subTest(signed_mismatch=key), self.assertRaises(ValueError):
                evidence_acceptance.validate(**changed)
        changed = dict(args)
        trust = json.loads(args["trust_bytes"])
        trust["v2_manifest_sha256"] = "f" * 64
        changed["trust_bytes"] = encoded(trust)
        changed["expected_trust_sha256"] = digest(changed["trust_bytes"])
        with self.assertRaises(ValueError):
            evidence_acceptance.validate(**changed)
        changed = dict(args)
        original = json.loads(args["original_request_bytes"])
        original["phase"] = "held-out"
        changed["original_request_bytes"] = encoded(original)
        changed["expected_original_request_sha256"] = digest(
            changed["original_request_bytes"]
        )
        acceptance = json.loads(args["acceptance_request_bytes"])
        acceptance["request_sha256"] = changed["expected_original_request_sha256"]
        self.resign(changed, encoded(acceptance))
        with self.assertRaises(ValueError):
            evidence_acceptance.validate(**changed)


class RoleCompositionTests(SigningFixture, unittest.TestCase):
    def test_v4_signed_network_observation_snapshots(self):
        args = self.inputs("calibration")
        cell = ("scan", "case", "load")
        manifest = json.loads(args["phase_manifest_bytes"])
        manifest["cells"] = [dict(zip(("family", "case", "load"), cell))]
        manifest_bytes = encoded(manifest)
        trust = json.loads(args["trust_bytes"])
        trust["phase_manifest_sha256"] = digest(manifest_bytes)
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        original = json.loads(args["original_request_bytes"])
        original["manifest_sha256"] = digest(manifest_bytes)
        original_bytes = encoded(original)
        args["expected_original_request_sha256"] = digest(original_bytes)
        descriptor = encoded(
            dict(
                format="release-evidence-v3",
                family=cell[0],
                case=cell[1],
                load=cell[2],
                phase="calibration",
                manifest_sha256=digest(manifest_bytes),
                build_receipt_sha256=trust["build_receipt_sha256"],
                score_plan_sha256="a" * 64,
                receipts_sha256="a" * 64,
                qualification_sha256=None,
                artifact_scope={},
                capture_scope={},
                attempts=[
                    dict(
                        slot_id="slot", fixed_sha256="1" * 64, candidate_sha256="2" * 64
                    )
                ],
            )
        )
        evidence_index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=digest(manifest_bytes),
                entries=[dict(path="descriptor", sha256=digest(descriptor))],
            )
        )
        observations = [
            encoded(dict(arm=arm, sample=arm)) for arm in ("fixed", "candidate")
        ]
        entries = [
            dict(
                family=cell[0],
                case=cell[1],
                load=cell[2],
                slot_id="slot",
                arm=arm,
                capture_sha256=pin * 64,
                sha256=digest(raw),
                path=arm,
            )
            for arm, pin, raw in zip(("fixed", "candidate"), ("1", "2"), observations)
        ]
        observation_index = encoded(
            dict(
                format="release-network-observation-index-v1",
                request_sha256=digest(original_bytes),
                entries=entries,
            )
        )
        acceptance = encoded(
            dict(
                format="release-evidence-acceptance-request-v4",
                request_sha256=digest(original_bytes),
                evidence_index_sha256=digest(evidence_index),
                network_observation_index_sha256=digest(observation_index),
                store_id="store",
            )
        )
        objects = [
            ("request", original_bytes),
            ("phase-manifest", manifest_bytes),
            ("evidence-index", evidence_index),
            ("evidence-acceptance-request", acceptance),
            ("evidence-owner-decision", self.signed("owner", acceptance)),
            ("evidence-custodian-decision", self.signed("custodian", acceptance)),
            (role_resolution.cell_role("evidence", *cell), descriptor),
            ("network-observation-index", observation_index),
        ]
        transport = []
        for number, (role, data) in enumerate(objects):
            path = (
                "descriptor"
                if role.startswith("evidence/")
                else "object-" + str(number)
            )
            (self.root / path).write_bytes(data)
            transport.append(dict(role=role, path=path, sha256=digest(data)))
        for arm, raw in zip(("fixed", "candidate"), observations):
            (self.root / arm).write_bytes(raw)
        fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)

        def resolver():
            return role_resolution.RoleResolver(
                fd,
                encoded(dict(format="release-inputs-v3", objects=transport)),
                max_map_bytes=100000,
                max_file_bytes=100000,
                max_total_bytes=1000000,
            )

        kwargs = {
            key: args[key]
            for key in (
                "trust_bytes",
                "expected_trust_sha256",
                "expected_mode",
                "expected_phase",
                "now_ns",
                "expected_original_request_sha256",
            )
        }
        kwargs["expected_cells"] = [cell]
        resolved = resolver().resolve_signed_network_observations(**kwargs)
        self.assertEqual(list(resolved.values()), observations)
        (self.root / "fixed").write_bytes(observations[0] + b" ")
        with self.assertRaises(ValueError):
            resolver().resolve_signed_network_observations(**kwargs)
        (self.root / "fixed").write_bytes(observations[0])
        swapped_index = encoded(
            dict(
                format="release-network-observation-index-v1",
                request_sha256=digest(original_bytes),
                entries=list(reversed(entries)),
            )
        )
        swapped_acceptance = encoded(
            dict(
                format="release-evidence-acceptance-request-v4",
                request_sha256=digest(original_bytes),
                evidence_index_sha256=digest(evidence_index),
                network_observation_index_sha256=digest(swapped_index),
                store_id="store",
            )
        )
        for number, data in (
            (3, swapped_acceptance),
            (4, self.signed("owner", swapped_acceptance)),
            (5, self.signed("custodian", swapped_acceptance)),
            (7, swapped_index),
        ):
            (self.root / ("object-" + str(number))).write_bytes(data)
            transport[number]["sha256"] = digest(data)
        with self.assertRaises(ValueError):
            resolver().resolve_signed_network_observations(**kwargs)
        (self.root / "object-4").write_bytes(b"{}")
        with self.assertRaises(ValueError):
            resolver().resolve_signed_network_observations(**kwargs)
        with self.assertRaisesRegex(
            ValueError, "independently trusted custody verifier required"
        ):
            resolver().replay_accepted_cells(
                scorer=None,
                build=None,
                artifact_scope={},
                cell_bindings={},
                **(kwargs | {"expected_mode": "real"})
            )

    def test_v4_signed_custody_to_binder(self):
        import copy
        import test_capture_binding

        fixture = test_capture_binding.CaptureBindingTest("test_valid_and_snapshot")
        fixture.setUp()
        base = fixture.args
        cell = base["expected_cell"]
        phase = "calibration"
        h = "a" * 64
        manifest = encoded(
            dict(
                format="release-calibration-manifest-v3",
                candidate_revision=base["candidate_revision"],
                candidate_tree=base["candidate_tree"],
                v2_manifest_sha256=h,
                cells=[dict(zip(("family", "case", "load"), cell))],
            )
        )
        reservation = json.loads(base["reservation_bytes"])
        reservation["manifest_sha256"] = digest(manifest)
        reservation_bytes = encoded(reservation)
        self.trust.update(
            candidate_revision=base["candidate_revision"],
            candidate_tree=base["candidate_tree"],
            phase_manifest_sha256=digest(manifest),
            reservation_sha256=digest(reservation_bytes),
            build_receipt_sha256=base["build_receipt_sha256"],
        )
        original = encoded(
            dict(
                format="release-request-v3",
                phase=phase,
                store_id="store",
                manifest_sha256=digest(manifest),
                build_receipt_sha256=base["build_receipt_sha256"],
                reservation_sha256=digest(reservation_bytes),
                cohort_commitment_sha256=h,
                score_plan_sha256=h,
                evidence_index_sha256=None,
                attempts=[
                    dict(family=cell[0], case=cell[1], load=cell[2], slot_id="slot")
                ],
            )
        )
        evidence = copy.deepcopy(base["evidence"])
        evidence.update(
            manifest_sha256=digest(manifest),
            score_plan_sha256=h,
            receipts_sha256=h,
            qualification_sha256=None,
        )
        descriptor = encoded(evidence)
        evidence_index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=digest(manifest),
                entries=[dict(path="descriptor", sha256=digest(descriptor))],
            )
        )
        records = []
        entries = []
        for arm in ("fixed", "candidate"):
            record = copy.deepcopy(base["trusted_observations"][("slot", arm)])
            record.update(
                request_sha256=digest(original),
                reservation_sha256=digest(reservation_bytes),
            )
            raw = encoded(record)
            records.append(raw)
            entries.append(
                dict(
                    family=cell[0],
                    case=cell[1],
                    load=cell[2],
                    slot_id="slot",
                    arm=arm,
                    capture_sha256=record["capture_sha256"],
                    sha256=digest(raw),
                    path=arm,
                )
            )
        observation_index = encoded(
            dict(
                format="release-network-observation-index-v1",
                request_sha256=digest(original),
                entries=entries,
            )
        )
        acceptance = encoded(
            dict(
                format="release-evidence-acceptance-request-v4",
                request_sha256=digest(original),
                evidence_index_sha256=digest(evidence_index),
                network_observation_index_sha256=digest(observation_index),
                store_id="store",
            )
        )
        objects = [
            ("request", original),
            ("phase-manifest", manifest),
            ("evidence-index", evidence_index),
            ("evidence-acceptance-request", acceptance),
            ("evidence-owner-decision", self.signed("owner", acceptance)),
            ("evidence-custodian-decision", self.signed("custodian", acceptance)),
            (role_resolution.cell_role("evidence", *cell), descriptor),
            ("network-observation-index", observation_index),
            ("reservation", reservation_bytes),
            ("reservation-conditions", base["conditions_bytes"]),
            ("lab-conditions", base["lab_conditions_bytes"]),
        ]
        transport = []
        for number, (role, data) in enumerate(objects):
            path = (
                "descriptor"
                if role.startswith("evidence/")
                else "object-" + str(number)
            )
            (self.root / path).write_bytes(data)
            transport.append(dict(role=role, path=path, sha256=digest(data)))
        for arm, raw in zip(("fixed", "candidate"), records):
            (self.root / arm).write_bytes(raw)
        fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)

        def resolver():
            return role_resolution.RoleResolver(
                fd,
                encoded(dict(format="release-inputs-v3", objects=transport)),
                max_map_bytes=100000,
                max_file_bytes=100000,
                max_total_bytes=1000000,
            )

        trust = encoded(self.trust)
        calls = []

        def verifier(*, observation_bytes, **identity):
            calls.append(identity)
            return dict(
                observation=json.loads(observation_bytes),
                capture_scope=copy.deepcopy(fixture.scope),
                boot_id="boot",
                namespace_id=None,
            )

        kwargs = dict(
            trust_bytes=trust,
            expected_trust_sha256=digest(trust),
            expected_mode="synthetic",
            expected_phase=phase,
            now_ns=10,
            expected_original_request_sha256=digest(original),
            expected_cells=[cell],
            expected_conditions_sha256=digest(base["conditions_bytes"]),
            expected_lab_conditions_sha256=digest(base["lab_conditions_bytes"]),
            trusted_custody_verifier=verifier,
        )
        self.assertEqual(
            resolver().verify_network_custody(**kwargs), {cell: fixture.scope}
        )
        self.assertEqual([item["arm"] for item in calls], ["fixed", "candidate"])
        (self.root / "candidate").write_bytes(records[1] + b" ")
        with self.assertRaises(ValueError):
            resolver().verify_network_custody(**kwargs)

    def test_composed_snapshots_and_mixed_cells(self):
        for phase in ("calibration", "held-out"):
            args = self.inputs(phase)
            cells = [("scan", "case/a", "load"), ("file", "case", "load")]
            manifest = json.loads(args["phase_manifest_bytes"])
            manifest["cells"] = [
                dict(zip(("family", "case", "load"), cell)) for cell in cells
            ]
            args["phase_manifest_bytes"] = encoded(manifest)
            trust = json.loads(args["trust_bytes"])
            trust["phase_manifest_sha256"] = digest(args["phase_manifest_bytes"])
            args["trust_bytes"] = encoded(trust)
            args["expected_trust_sha256"] = digest(args["trust_bytes"])
            original = json.loads(args["original_request_bytes"])
            original["manifest_sha256"] = trust["phase_manifest_sha256"]
            args["original_request_bytes"] = encoded(original)
            args["expected_original_request_sha256"] = digest(
                args["original_request_bytes"]
            )
            descriptors = [
                encoded(
                    dict(
                        format="release-evidence-v3",
                        family=cell[0],
                        case=cell[1],
                        load=cell[2],
                        phase=phase,
                        manifest_sha256=trust["phase_manifest_sha256"],
                        build_receipt_sha256=trust["build_receipt_sha256"],
                        score_plan_sha256="a" * 64,
                        receipts_sha256="a" * 64,
                        qualification_sha256=None,
                        artifact_scope={},
                        capture_scope={},
                        attempts=[],
                    )
                )
                for cell in cells
            ]
            index = dict(
                format="release-evidence-index-v3",
                manifest_sha256=trust["phase_manifest_sha256"],
                entries=[
                    dict(path="index/" + str(i), sha256=digest(data))
                    for i, data in enumerate(descriptors)
                ],
            )
            args["evidence_index_bytes"] = encoded(index)
            acceptance = encoded(
                dict(
                    format="release-evidence-acceptance-request-v3",
                    request_sha256=args["expected_original_request_sha256"],
                    evidence_index_sha256=digest(args["evidence_index_bytes"]),
                    store_id="store",
                )
            )
            self.resign(args, acceptance)
            objects = [
                ("request", args["original_request_bytes"]),
                ("phase-manifest", args["phase_manifest_bytes"]),
                ("evidence-index", args["evidence_index_bytes"]),
                ("evidence-acceptance-request", acceptance),
                ("evidence-owner-decision", args["owner_bytes"]),
                ("evidence-custodian-decision", args["custodian_bytes"]),
            ]
            objects += [
                (role_resolution.cell_role("evidence", *cell), data)
                for cell, data in zip(cells, descriptors)
            ]
            entries = []
            for i, (role, data) in enumerate(objects):
                path = "nested/object-2" if i == 2 else "object-" + str(i)
                (self.root / path).parent.mkdir(parents=True, exist_ok=True)
                (self.root / path).write_bytes(data)
                entries.append(dict(role=role, path=path, sha256=digest(data)))
            for i, data in enumerate(descriptors):
                target = self.root / "nested" / "index" / str(i)
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
            fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
            self.addCleanup(os.close, fd)

            def resolver(items=entries):
                return role_resolution.RoleResolver(
                    fd,
                    encoded(dict(format="release-inputs-v3", objects=items)),
                    max_map_bytes=100000,
                    max_file_bytes=100000,
                    max_total_bytes=1000000,
                )

            kwargs = {
                key: args[key]
                for key in (
                    "trust_bytes",
                    "expected_trust_sha256",
                    "expected_mode",
                    "expected_phase",
                    "now_ns",
                    "expected_original_request_sha256",
                )
            }
            kwargs["expected_cells"] = cells
            result = resolver().validate_evidence_acceptance(**kwargs)
            self.assertEqual(result[-1], tuple(descriptors))
            target = self.root / "nested" / "index" / "0"
            target.write_bytes(b"wrong")
            with self.assertRaises((ValueError, OSError)):
                resolver().validate_evidence_acceptance(**kwargs)
            target.unlink()
            with self.assertRaises((ValueError, OSError)):
                resolver().validate_evidence_acceptance(**kwargs)
            target.symlink_to(self.root / entries[-2]["path"])
            with self.assertRaises((ValueError, OSError)):
                resolver().validate_evidence_acceptance(**kwargs)
            target.unlink()
            target.write_bytes(descriptors[0])
            total_without_index_targets = sum(len(data) for _, data in objects)
            limited = role_resolution.RoleResolver(
                fd,
                encoded(dict(format="release-inputs-v3", objects=entries)),
                max_map_bytes=100000,
                max_file_bytes=100000,
                max_total_bytes=total_without_index_targets,
            )
            with self.assertRaises(ValueError):
                limited.validate_evidence_acceptance(**kwargs)
            index["entries"][0]["path"] = "../object-6"
            traversal = encoded(index)
            (self.root / entries[2]["path"]).write_bytes(traversal)
            entries[2]["sha256"] = digest(traversal)
            traversal_acceptance = encoded(
                dict(
                    format="release-evidence-acceptance-request-v3",
                    request_sha256=args["expected_original_request_sha256"],
                    evidence_index_sha256=digest(traversal),
                    store_id="store",
                )
            )
            for i, data in (
                (3, traversal_acceptance),
                (4, self.signed("owner", traversal_acceptance)),
                (5, self.signed("custodian", traversal_acceptance)),
            ):
                (self.root / entries[i]["path"]).write_bytes(data)
                entries[i]["sha256"] = digest(data)
            with self.assertRaises(ValueError):
                resolver().validate_evidence_acceptance(**kwargs)
            index["entries"][0]["path"] = "index/0"
            (self.root / entries[2]["path"]).write_bytes(args["evidence_index_bytes"])
            entries[2]["sha256"] = digest(args["evidence_index_bytes"])
            for i, data in (
                (3, acceptance),
                (4, args["owner_bytes"]),
                (5, args["custodian_bytes"]),
            ):
                (self.root / entries[i]["path"]).write_bytes(data)
                entries[i]["sha256"] = digest(data)
            for changed in (list(reversed(cells)), cells[:1], [cells[0]] * 2):
                with self.assertRaises(ValueError):
                    resolver().validate_evidence_acceptance(
                        **dict(kwargs, expected_cells=changed)
                    )
            swapped = [dict(x) for x in entries]
            swapped[-2]["sha256"], swapped[-1]["sha256"] = (
                swapped[-1]["sha256"],
                swapped[-2]["sha256"],
            )
            swapped[-2]["path"], swapped[-1]["path"] = (
                swapped[-1]["path"],
                swapped[-2]["path"],
            )
            with self.assertRaises(ValueError):
                resolver(swapped).validate_evidence_acceptance(**kwargs)
            with self.assertRaises(ValueError):
                resolver().validate_evidence_acceptance(
                    **dict(kwargs, expected_original_request_sha256="f" * 64)
                )
            with self.assertRaises(ValueError):
                resolver().validate_evidence_acceptance(**dict(kwargs, now_ns=20))
            # Re-sign a coherent index and map whose descriptor contents are swapped.
            swapped_data = list(reversed(descriptors))
            for i, data in enumerate(swapped_data):
                index["entries"][i]["sha256"] = digest(data)
                (self.root / entries[-2 + i]["path"]).write_bytes(data)
                entries[-2 + i]["sha256"] = digest(data)
            index_bytes = encoded(index)
            (self.root / entries[2]["path"]).write_bytes(index_bytes)
            entries[2]["sha256"] = digest(index_bytes)
            acceptance = encoded(
                dict(
                    format="release-evidence-acceptance-request-v3",
                    request_sha256=args["expected_original_request_sha256"],
                    evidence_index_sha256=digest(index_bytes),
                    store_id="store",
                )
            )
            for i, data in (
                (3, acceptance),
                (4, self.signed("owner", acceptance)),
                (5, self.signed("custodian", acceptance)),
            ):
                (self.root / entries[i]["path"]).write_bytes(data)
                entries[i]["sha256"] = digest(data)
            with self.assertRaises(ValueError):
                resolver().validate_evidence_acceptance(**kwargs)


class SignedReplayControl(SigningFixture, unittest.TestCase):
    def test_signed_single_cell_synthetic_matrix(self):
        # One synthetic cell exercises the composition; it is not a release matrix.
        captures = self.root / "nested" / "captures"
        captures.mkdir(parents=True)
        plan, receipts = fixture(captures, count=1, repeats=6, reserves=0)
        _, cell = prepare()
        plan_bytes = encoded(plan)
        cell.update(
            score_plan_sha256=digest(plan_bytes),
            geometry=plan["primary"][0]["arm_descriptor"]["geometry"],
            controls=plan["settings"],
            classes=plan["classes"],
            objective=plan["objective"],
        )
        key = tuple(cell[k] for k in ("family", "case", "load"))
        receipts["plan_sha256"] = digest(plan_bytes)
        receipts_bytes = encoded(receipts)
        manifest = encoded(
            dict(
                format="release-calibration-manifest-v3",
                candidate_revision=self.trust["candidate_revision"],
                candidate_tree=self.trust["candidate_tree"],
                v2_manifest_sha256=self.trust["v2_manifest_sha256"],
                cells=[cell],
            )
        )
        self.trust["phase_manifest_sha256"] = digest(manifest)
        h = self.trust["build_receipt_sha256"]
        original = encoded(
            dict(
                format="release-request-v3",
                phase="calibration",
                store_id="store",
                manifest_sha256=digest(manifest),
                build_receipt_sha256=h,
                reservation_sha256=h,
                cohort_commitment_sha256=h,
                score_plan_sha256=h,
                evidence_index_sha256=None,
                attempts=[],
            )
        )
        artifact = dict(revision="x", tree="y", binaries={}, dependencies={})
        capture = dict(
            host_id="host",
            boot_id="boot",
            cgroup_id="group",
            cpus=[1, 2],
            memory_max_bytes=1,
            memory_swap_max_bytes=0,
            scratch_max_bytes=1,
            network="none",
        )
        pins = {
            (slot["id"], arm): receipts["pairs"]
            .get(slot["id"], {})
            .get(arm, {})
            .get("sha256")
            for slot in plan["primary"]
            for arm in ("fixed", "candidate")
        }
        descriptor = encoded(
            dict(
                format="release-evidence-v3",
                **{k: cell[k] for k in ("family", "case", "load")},
                phase="calibration",
                score_plan_sha256=digest(plan_bytes),
                receipts_sha256=digest(receipts_bytes),
                qualification_sha256=None,
                build_receipt_sha256=h,
                manifest_sha256=digest(manifest),
                artifact_scope=artifact,
                capture_scope=capture,
                attempts=[
                    dict(
                        slot_id=slot["id"],
                        order=slot["order"],
                        descriptor_sha256=slot["ledger_sha256"],
                        fixed_sha256=pins[(slot["id"], "fixed")],
                        candidate_sha256=pins[(slot["id"], "candidate")],
                    )
                    for slot in plan["primary"]
                ]
            )
        )
        index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=digest(manifest),
                entries=[dict(path="descriptor", sha256=digest(descriptor))],
            )
        )
        acceptance = encoded(
            dict(
                format="release-evidence-acceptance-request-v3",
                request_sha256=digest(original),
                evidence_index_sha256=digest(index),
                store_id="store",
            )
        )
        objects = [
            ("request", original, "request"),
            ("phase-manifest", manifest, "manifest"),
            ("evidence-index", index, "index"),
            ("evidence-acceptance-request", acceptance, "acceptance"),
            (
                "evidence-owner-decision",
                self.signed("owner", acceptance),
                "owner-decision",
            ),
            (
                "evidence-custodian-decision",
                self.signed("custodian", acceptance),
                "custodian-decision",
            ),
            (role_resolution.cell_role("evidence", *key), descriptor, "descriptor"),
            (role_resolution.cell_role("score-plan", *key), plan_bytes, "plan"),
            (
                role_resolution.cell_role("receipts", *key),
                receipts_bytes,
                "nested/captures/receipts",
            ),
        ]
        entries = []
        for role, data, path in objects:
            (self.root / path).write_bytes(data)
            entries.append(dict(role=role, path=path, sha256=digest(data)))
        fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)

        def resolver(items):
            return role_resolution.RoleResolver(
                fd,
                encoded(dict(format="release-inputs-v3", objects=items)),
                max_map_bytes=100000,
                max_file_bytes=1000000,
                max_total_bytes=10000000,
            )

        trust = encoded(self.trust)
        args = dict(
            scorer=score,
            trust_bytes=trust,
            expected_trust_sha256=digest(trust),
            expected_mode="synthetic",
            expected_phase="calibration",
            now_ns=10,
            expected_original_request_sha256=digest(original),
            expected_cells=[key],
            build=None,
            artifact_scope=artifact,
            cell_bindings={
                key: dict(
                    capture_scope=capture,
                    capture_pins=pins,
                    arm_binary_roles={},
                    max_capture_bytes=1000000,
                    max_total_bytes=20000000,
                )
            },
        )
        with self.assertRaisesRegex(ValueError, "real-mode custody"):
            resolver(entries).replay_accepted_cells(**args, population_audit=True)
        reports = resolver(entries).replay_accepted_cells(**args)
        self.assertEqual(list(reports), [key])
        self.assertEqual(reports[key]["format"], "paired-score-report-v1")
        report_bytes = json.dumps(reports[key], default=float).encode("utf-8")
        matrix = dict(
            format="release-score-v3",
            manifest_sha256=digest(manifest),
            evidence_index_sha256=digest(index),
            status="inconclusive",
            cells=[
                dict(
                    family=key[0],
                    case=key[1],
                    load=key[2],
                    status="inconclusive",
                    report_sha256=digest(report_bytes),
                    reasons=[],
                )
            ],
        )
        matrix_bytes = encoded(matrix)
        (self.root / "matrix").write_bytes(matrix_bytes)
        (self.root / "report").write_bytes(report_bytes)
        report_role = role_resolution.cell_role("score-report", *key)
        report_entries = entries + [
            dict(role="matrix-score", path="matrix", sha256=digest(matrix_bytes)),
            dict(role=report_role, path="report", sha256=digest(report_bytes)),
        ]
        bindings = dict(
            matrix_sha256=digest(matrix_bytes),
            manifest_sha256=digest(manifest),
            evidence_index_sha256=digest(index),
            expected_cells=[key],
            replay_reports=reports,
            cell_outcomes={key: dict(status="inconclusive", reasons=[])},
        )
        self.assertEqual(
            resolver(report_entries).validate_report_bindings(**bindings), matrix
        )
        for change in (
            dict(matrix_sha256="f" * 64),
            dict(manifest_sha256="f" * 64),
            dict(evidence_index_sha256="f" * 64),
            dict(expected_cells=[("file", key[1], key[2])]),
            dict(cell_outcomes={key: dict(status="pass", reasons=[])}),
        ):
            with self.assertRaises(ValueError):
                resolver(report_entries).validate_report_bindings(**(bindings | change))
        with self.assertRaises(ValueError):
            resolver(report_entries[:-1]).validate_report_bindings(**bindings)
        (self.root / "report").write_bytes(report_bytes + b" ")
        with self.assertRaises(ValueError):
            resolver(report_entries).validate_report_bindings(**bindings)
        (self.root / "report").write_bytes(report_bytes)
        changed = json.loads(report_bytes)
        changed["status"] = "substituted"
        substituted = encoded(changed)
        (self.root / "report").write_bytes(substituted)
        matrix["cells"][0]["report_sha256"] = digest(substituted)
        altered_matrix = encoded(matrix)
        (self.root / "matrix").write_bytes(altered_matrix)
        altered_entries = entries + [
            dict(role="matrix-score", path="matrix", sha256=digest(altered_matrix)),
            dict(role=report_role, path="report", sha256=digest(substituted)),
        ]
        with self.assertRaises(ValueError):
            resolver(altered_entries).validate_report_bindings(
                **(bindings | dict(matrix_sha256=digest(altered_matrix)))
            )
        with self.assertRaises(ValueError):
            resolver(
                [
                    entry
                    for entry in entries
                    if entry["role"] != "evidence-owner-decision"
                ]
            ).replay_accepted_cells(**args)


class PopulationAuditCompositionTests(unittest.TestCase):
    def test_real_custody_and_replay_are_composed_before_audit(self):
        from types import SimpleNamespace
        from unittest.mock import Mock, patch
        import metric_registry
        import scoring

        key = ("scan", "case", "nominal")
        h = "a" * 64
        cell = dict(
            family=key[0],
            case=key[1],
            load=key[2],
            score_plan_sha256=h,
            qualification_sha256=None,
        )
        trust = encoded(dict(phase_manifest_sha256=h, build_receipt_sha256=h))
        manifest = encoded(dict(cells=[cell]))
        index = encoded(dict(entries=[dict(sha256=h)]))
        scope = {"scope": "trusted"}
        artifact = {"build": "trusted"}
        descriptor = encoded(
            dict(
                artifact_scope=artifact,
                capture_scope=scope,
                score_plan_sha256=h,
                qualification_sha256=None,
                receipts_sha256=h,
                attempts=[],
            )
        )
        accepted = (
            b"request",
            manifest,
            b"acceptance",
            b"owner",
            b"custodian",
            index,
            [descriptor],
        )
        plan = {"pinned": True}
        report = {"format": "paired-score-report-v1"}
        audit = {"status": "inconclusive", "population_complete": False}
        resolver = object.__new__(role_resolution.RoleResolver)
        resolver.validate_evidence_acceptance = Mock(return_value=accepted)
        resolver._verify_network_custody = Mock(return_value={key: scope})
        resolver.resolve_replay_inputs = Mock(return_value=(b"plan", b"receipts"))
        resolver.replay_cell = Mock(return_value=report)
        scorer = SimpleNamespace(decode_json=lambda raw: {})
        args = dict(
            scorer=scorer,
            trust_bytes=trust,
            expected_trust_sha256=h,
            expected_mode="real",
            expected_phase="calibration",
            now_ns=1,
            expected_original_request_sha256=h,
            expected_cells=[key],
            build={},
            artifact_scope=artifact,
            cell_bindings={
                key: dict(
                    capture_scope=scope,
                    capture_pins={},
                    arm_binary_roles={},
                    max_capture_bytes=1,
                    max_total_bytes=1,
                )
            },
            trusted_custody_verifier=lambda **kwargs: None,
        )
        with patch.object(
            scoring, "validate_score_plan", return_value=plan
        ), patch.object(scoring, "validate_evidence", return_value=[]), patch.object(
            metric_registry, "audit_cell_populations", return_value=audit
        ) as check:
            self.assertEqual(
                resolver.replay_accepted_cells(**args, population_audit=True),
                {key: {"replay": report, "population_audit": audit}},
            )
            check.assert_called_once_with(scorer, plan, report)
            resolver._verify_network_custody.assert_called_once()
            self.assertEqual(resolver.resolve_replay_inputs.call_count, 1)
            self.assertEqual(resolver.replay_accepted_cells(**args), {key: report})
            with self.assertRaises(ValueError):
                resolver.replay_accepted_cells(
                    **dict(args, trusted_custody_verifier=None), population_audit=True
                )
            resolver._verify_network_custody.side_effect = ValueError("bad custody")
            with self.assertRaisesRegex(ValueError, "bad custody"):
                resolver.replay_accepted_cells(**args, population_audit=True)
            self.assertEqual(check.call_count, 1)


if __name__ == "__main__":
    unittest.main()
