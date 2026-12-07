import copy
import os
import subprocess
import unittest

import qualification
import role_resolution
import scoring
import test_authority
import test_scoring


class QualificationTests(unittest.TestCase):
    def setUp(self):
        test_authority.AuthorityTests.setUp(self)
        fixture = test_scoring.PhaseManifestTests()
        fixture.setUp()
        self.expected = fixture.expected
        v2 = test_authority.encoded(fixture.v2)
        calibration = fixture.manifest
        calibration["v2_manifest_sha256"] = test_authority.digest(v2)
        cal = test_authority.encoded(calibration)
        self.artifact_scope = dict(
            revision=self.trust["candidate_revision"],
            tree=self.trust["candidate_tree"],
            binaries={"fixture": "a" * 64, "other": "b" * 64},
            dependencies={"lib": "c" * 64},
        )
        descriptors = [
            test_authority.encoded(
                dict(
                    format="release-evidence-v3",
                    family=f,
                    case=c,
                    load=l,
                    phase="calibration",
                    score_plan_sha256=calibration["cells"][i]["score_plan_sha256"],
                    receipts_sha256="d" * 64,
                    qualification_sha256=None,
                    build_receipt_sha256=self.trust["build_receipt_sha256"],
                    manifest_sha256=test_authority.digest(cal),
                    artifact_scope=copy.deepcopy(self.artifact_scope),
                    capture_scope={},
                    attempts=[],
                )
            )
            for i, (f, c, l) in enumerate(self.expected)
        ]
        hashes = [test_authority.digest(raw) for raw in descriptors]
        index = test_authority.encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=test_authority.digest(cal),
                entries=[dict(path=str(i), sha256=h) for i, h in enumerate(hashes)],
            )
        )
        report = test_authority.encoded(
            dict(
                format="release-score-v3",
                manifest_sha256=test_authority.digest(cal),
                evidence_index_sha256=test_authority.digest(index),
                status="inconclusive",
                cells=[
                    dict(
                        family=f,
                        case=c,
                        load=l,
                        status="inconclusive",
                        report_sha256="a" * 64,
                        reasons=[],
                    )
                    for f, c, l in self.expected
                ],
            )
        )
        cell = calibration["cells"][0]
        qual = {
            k: copy.deepcopy(cell[k])
            for k in (
                "family",
                "case",
                "load",
                "geometry",
                "controls",
                "classes",
                "objective",
            )
        }
        qual.update(
            format="release-qualification-v3",
            required_metrics=["p99"],
            observation_rules={
                "p99": dict(scope="class", source="native.latency", minimum_count=1)
            },
            independence_rules=dict(scoring._INDEPENDENCE),
            calibration_evidence_sha256=test_authority.digest(report),
            calibration_manifest_sha256=test_authority.digest(cal),
        )
        q = test_authority.encoded(qual)
        held = copy.deepcopy(calibration)
        held["format"] = "release-manifest-v3"
        for item in held["cells"]:
            item["qualification_sha256"] = test_authority.digest(q)
        held = test_authority.encoded(held)
        self.trust.update(
            phase="held-out",
            phase_manifest_sha256=test_authority.digest(held),
            v2_manifest_sha256=test_authority.digest(v2),
        )
        trust = test_authority.encoded(self.trust)
        req = test_authority.encoded(
            dict(
                format="release-qualification-request-v3",
                qualification_sha256=test_authority.digest(q),
                candidate_revision=self.trust["candidate_revision"],
                candidate_tree=self.trust["candidate_tree"],
                store_id="store",
            )
        )
        self.args = dict(
            trust_bytes=trust,
            expected_trust_sha256=test_authority.digest(trust),
            expected_mode="synthetic",
            now_ns=10,
            request_bytes=req,
            owner_bytes=self.sign("owner", req),
            custodian_bytes=self.sign("custodian", req),
            qualification_bytes=q,
            heldout_manifest_bytes=held,
            calibration_manifest_bytes=cal,
            calibration_report_bytes=report,
            calibration_index_bytes=index,
            calibration_descriptor_sha256s=hashes,
            calibration_descriptors=descriptors,
            verified_artifact_scope=self.artifact_scope,
            v2_manifest_bytes=v2,
            expected_cells=self.expected,
            cell_identity=self.expected[0],
        )

    def sign(self, role, req):
        payload = dict(
            format="release-decision-payload-v3",
            decision_id=role,
            role=role,
            action="allow",
            phase="qualification",
            request_sha256=test_authority.digest(req),
            store_id="store",
            not_before_ns=10,
            expires_ns=20,
        )
        message, signature = self.root / "message", self.root / "signature"
        message.write_bytes(test_authority.encoded(payload))
        subprocess.run(
            [
                "/usr/bin/openssl",
                "pkeyutl",
                "-sign",
                "-rawin",
                "-inkey",
                str(self.keys[role][0]),
                "-in",
                str(message),
                "-out",
                str(signature),
            ],
            check=True,
        )
        return test_authority.encoded(
            dict(
                format="release-decision-v3",
                role=role,
                key_id=self.trust[role + "_key_id"],
                payload=payload,
                signature=signature.read_bytes().hex(),
            )
        )

    def resolve(self, *, cell=None, replacements=None, data=None, **overrides):
        if data is None:
            data = self.args
        cell = cell or data["cell_identity"]
        roles = {
            role_resolution.cell_role("qualification-request", *cell): data[
                "request_bytes"
            ],
            role_resolution.cell_role("qualification-owner-decision", *cell): data[
                "owner_bytes"
            ],
            role_resolution.cell_role("qualification-custodian-decision", *cell): data[
                "custodian_bytes"
            ],
            role_resolution.cell_role("qualification", *cell): data[
                "qualification_bytes"
            ],
            role_resolution.cell_role("calibration-report", *cell): data[
                "calibration_report_bytes"
            ],
            role_resolution.cell_role("calibration-manifest", *cell): data[
                "calibration_manifest_bytes"
            ],
        }
        roles.update(replacements or {})
        entries = []
        for i, (role, value) in enumerate(roles.items()):
            (self.root / str(i)).write_bytes(value)
            entries.append(
                dict(role=role, sha256=test_authority.digest(value), path=str(i))
            )
        fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        try:
            resolver = role_resolution.RoleResolver(
                fd,
                test_authority.encoded(
                    dict(format="release-inputs-v3", objects=entries)
                ),
                max_map_bytes=100000,
                max_file_bytes=100000,
                max_total_bytes=600000,
            )
            kwargs = {
                k: data[k]
                for k in (
                    "trust_bytes",
                    "expected_trust_sha256",
                    "expected_mode",
                    "now_ns",
                    "heldout_manifest_bytes",
                    "v2_manifest_bytes",
                    "expected_cells",
                    "calibration_index_bytes",
                    "calibration_descriptor_sha256s",
                    "calibration_descriptors",
                    "verified_artifact_scope",
                )
            }
            kwargs.update(overrides)
            return resolver.validate_qualification(cell_identity=cell, **kwargs)
        finally:
            os.close(fd)

    def test_role_bound_qualification(self):
        self.assertIsNone(self.resolve())
        other = self.expected[1]
        req = test_authority.encoded(
            dict(
                format="release-qualification-request-v3",
                qualification_sha256="b" * 64,
                candidate_revision=self.trust["candidate_revision"],
                candidate_tree=self.trust["candidate_tree"],
                store_id="store",
            )
        )
        swaps = {
            role_resolution.cell_role("qualification-request", *self.expected[0]): req,
            role_resolution.cell_role(
                "qualification-owner-decision", *self.expected[0]
            ): self.sign("owner", req),
            role_resolution.cell_role(
                "qualification-custodian-decision", *self.expected[0]
            ): self.sign("custodian", req),
        }
        with self.assertRaises(ValueError):
            self.resolve(replacements=swaps)
        with self.assertRaises(ValueError):
            self.resolve(cell=other)
        for kind in ("qualification", "calibration-report", "calibration-manifest"):
            with self.subTest(kind=kind), self.assertRaises(ValueError):
                self.resolve(
                    replacements={
                        role_resolution.cell_role(kind, *self.expected[0]): b"{}"
                    }
                )
        with self.assertRaises(ValueError):
            self.resolve(calibration_descriptor_sha256s=["b" * 64] * len(self.expected))
        with self.assertRaises(ValueError):
            self.resolve(
                heldout_manifest_bytes=self.args["heldout_manifest_bytes"] + b" "
            )

    def test_resigned_calibration_descriptor_mismatch(self):
        import json

        for field in (
            "build_receipt_sha256",
            "family",
            "phase",
            "qualification_sha256",
            "manifest_sha256",
            "score_plan_sha256",
            "revision",
            "tree",
            "binary_changed",
            "dependency_changed",
            "binary_missing",
            "dependency_extra",
            "binary_swap",
        ):
            with self.subTest(field=field):
                args = dict(self.args)
                descriptors = list(args["calibration_descriptors"])
                descriptor = json.loads(descriptors[0])
                if field == "binary_changed":
                    descriptor["artifact_scope"]["binaries"]["fixture"] = "f" * 64
                elif field == "dependency_changed":
                    descriptor["artifact_scope"]["dependencies"]["lib"] = "f" * 64
                elif field == "binary_missing":
                    del descriptor["artifact_scope"]["binaries"]["fixture"]
                elif field == "dependency_extra":
                    descriptor["artifact_scope"]["dependencies"]["other"] = "d" * 64
                elif field == "binary_swap":
                    binaries = descriptor["artifact_scope"]["binaries"]
                    binaries["fixture"], binaries["other"] = (
                        binaries["other"],
                        binaries["fixture"],
                    )
                elif field in ("revision", "tree"):
                    descriptor["artifact_scope"][field] = "f" * 40
                elif field == "family":
                    descriptor[field] = "chase"
                elif field == "phase":
                    descriptor[field] = "held-out"
                else:
                    descriptor[field] = "f" * 64
                descriptors[0] = test_authority.encoded(descriptor)
                hashes = [test_authority.digest(raw) for raw in descriptors]
                index = json.loads(args["calibration_index_bytes"])
                for entry, pin in zip(index["entries"], hashes):
                    entry["sha256"] = pin
                index_bytes = test_authority.encoded(index)
                report = json.loads(args["calibration_report_bytes"])
                report["evidence_index_sha256"] = test_authority.digest(index_bytes)
                report_bytes = test_authority.encoded(report)
                qual = json.loads(args["qualification_bytes"])
                qual["calibration_evidence_sha256"] = test_authority.digest(
                    report_bytes
                )
                qual_bytes = test_authority.encoded(qual)
                held = json.loads(args["heldout_manifest_bytes"])
                held["cells"][0]["qualification_sha256"] = test_authority.digest(
                    qual_bytes
                )
                held_bytes = test_authority.encoded(held)
                trust = json.loads(args["trust_bytes"])
                trust["phase_manifest_sha256"] = test_authority.digest(held_bytes)
                self.trust = trust
                trust_bytes = test_authority.encoded(trust)
                request = json.loads(args["request_bytes"])
                request["qualification_sha256"] = test_authority.digest(qual_bytes)
                request_bytes = test_authority.encoded(request)
                args.update(
                    calibration_descriptors=descriptors,
                    calibration_descriptor_sha256s=hashes,
                    calibration_index_bytes=index_bytes,
                    calibration_report_bytes=report_bytes,
                    qualification_bytes=qual_bytes,
                    heldout_manifest_bytes=held_bytes,
                    trust_bytes=trust_bytes,
                    expected_trust_sha256=test_authority.digest(trust_bytes),
                    request_bytes=request_bytes,
                    owner_bytes=self.sign("owner", request_bytes),
                    custodian_bytes=self.sign("custodian", request_bytes),
                )
                with self.assertRaisesRegex(
                    ValueError, "descriptor identity or build mismatch"
                ):
                    qualification.validate(**args)

    def test_signed_v4_native_plan_binding(self):
        import json
        import metric_registry
        import test_plan_binding
        from whole_arm_descriptor import commitment

        plan, cell, build = test_plan_binding.native_plan("held-out")
        build.update(
            revision=self.trust["candidate_revision"], tree=self.trust["candidate_tree"]
        )
        for slot in plan["primary"] + plan["reserve"]:
            slot["arm_descriptor"]["build"] = dict(build)
            slot["ledger_sha256"] = commitment(slot["arm_descriptor"])
        plan_bytes = test_authority.encoded(plan)
        cell["score_plan_sha256"] = test_authority.digest(plan_bytes)
        cell["evidence_schema"] = "release-evidence-v3"
        index = 4
        # Match the existing independently bound calibration cell identity.
        plan["case"] = self.expected[index][1]
        for slot in plan["primary"] + plan["reserve"]:
            slot["arm_descriptor"]["case"] = plan["case"]
            slot["ledger_sha256"] = commitment(slot["arm_descriptor"])
        cell["case"] = plan["case"]
        plan_bytes = test_authority.encoded(plan)
        cell["score_plan_sha256"] = test_authority.digest(plan_bytes)
        registry = metric_registry.derive(test_plan_binding.score, plan)
        qual = {
            k: copy.deepcopy(cell[k])
            for k in (
                "family",
                "case",
                "load",
                "geometry",
                "controls",
                "classes",
                "objective",
            )
        }
        qual.update(
            format="release-qualification-v4",
            metric_registry=metric_registry.VERSION,
            metric_requirements=registry,
            independence_rules=dict(scoring._INDEPENDENCE),
            calibration_evidence_sha256=test_authority.digest(
                self.args["calibration_report_bytes"]
            ),
            calibration_manifest_sha256=test_authority.digest(
                self.args["calibration_manifest_bytes"]
            ),
        )

        def signed_args(qualification_record):
            q = test_authority.encoded(qualification_record)
            held = json.loads(self.args["heldout_manifest_bytes"])
            held["cells"][index] = dict(
                cell, qualification_sha256=test_authority.digest(q)
            )
            held_bytes = test_authority.encoded(held)
            trust = json.loads(self.args["trust_bytes"])
            trust["phase_manifest_sha256"] = test_authority.digest(held_bytes)
            self.trust = trust
            trust_bytes = test_authority.encoded(trust)
            request = json.loads(self.args["request_bytes"])
            request["qualification_sha256"] = test_authority.digest(q)
            request_bytes = test_authority.encoded(request)
            return dict(
                self.args,
                qualification_bytes=q,
                heldout_manifest_bytes=held_bytes,
                trust_bytes=trust_bytes,
                expected_trust_sha256=test_authority.digest(trust_bytes),
                request_bytes=request_bytes,
                owner_bytes=self.sign("owner", request_bytes),
                custodian_bytes=self.sign("custodian", request_bytes),
                cell_identity=self.expected[index],
                scorer=test_plan_binding.score,
                plan_bytes=plan_bytes,
                independent_build=build,
            )

        args = signed_args(qual)
        self.assertIsNone(qualification.validate(**args))
        plan_role = role_resolution.cell_role("score-plan", *args["cell_identity"])
        self.assertIsNone(
            self.resolve(
                data=args,
                replacements={plan_role: plan_bytes},
                scorer=test_plan_binding.score,
                independent_build=build,
            )
        )
        for replacements in (None, {plan_role: plan_bytes + b" "}):
            with self.subTest(replacements=replacements is not None), self.assertRaises(
                ValueError
            ):
                self.resolve(
                    data=args,
                    replacements=replacements,
                    scorer=test_plan_binding.score,
                    independent_build=build,
                )
        with self.assertRaises(ValueError):
            qualification.validate(**dict(args, plan_bytes=plan_bytes + b" "))
        with self.assertRaises(ValueError):
            qualification.validate(
                **dict(args, independent_build=dict(build, manifest_sha256="f" * 64))
            )
        bad = copy.deepcopy(qual)
        bad["metric_requirements"][0]["source"] = "sampled"
        with self.assertRaises(ValueError):
            qualification.validate(**signed_args(bad))

    def test_binding_and_tampering(self):
        self.assertIsNone(qualification.validate(**self.args))
        for key in (
            "request_bytes",
            "owner_bytes",
            "custodian_bytes",
            "qualification_bytes",
            "heldout_manifest_bytes",
            "calibration_manifest_bytes",
            "calibration_report_bytes",
            "calibration_index_bytes",
            "v2_manifest_bytes",
        ):
            changed = dict(
                self.args,
                **{
                    key: (
                        b"{}"
                        if key in ("owner_bytes", "custodian_bytes")
                        else self.args[key] + b" "
                    )
                }
            )
            with self.subTest(key=key), self.assertRaises(ValueError):
                qualification.validate(**changed)
        for key, value in (
            ("cell_identity", self.expected[1]),
            ("calibration_descriptor_sha256s", ["b" * 64] * len(self.expected)),
            ("expected_cells", list(reversed(self.expected))),
            ("now_ns", 20),
        ):
            with self.subTest(key=key), self.assertRaises(ValueError):
                qualification.validate(**dict(self.args, **{key: value}))


if __name__ == "__main__":
    unittest.main()
