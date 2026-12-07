import sqlite3
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path

import authority
import claims
import composition
import request
import test_authority
import test_plan_binding
from test_authority import encoded, digest
from test_request import fixture


class CompositionTests(unittest.TestCase):
    def setUp(self):
        helper = test_authority.AuthorityTests("test_signed_request_and_boundaries")
        helper.setUp()
        self.addCleanup(helper.doCleanups)
        self.helper = helper
        inputs = fixture()
        pins = inputs.pop("pins")
        helper.trust.update(
            candidate_revision=pins["revision"],
            candidate_tree=pins["tree"],
            phase_manifest_sha256=pins["manifest"],
            reservation_sha256=pins["reservation"],
            build_receipt_sha256=pins["build_receipt"],
        )
        trust = encoded(helper.trust)

        def decision(role):
            payload = dict(
                format="release-decision-payload-v3",
                decision_id=role,
                role=role,
                action="allow",
                phase="calibration",
                request_sha256=digest(inputs["request_bytes"]),
                store_id="store",
                not_before_ns=0,
                expires_ns=10,
            )
            message, signature = helper.root / "message", helper.root / "signature"
            message.write_bytes(encoded(payload))
            subprocess.run(
                [
                    "/usr/bin/openssl",
                    "pkeyutl",
                    "-sign",
                    "-rawin",
                    "-inkey",
                    str(helper.keys[role][0]),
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
                    key_id=helper.trust[role + "_key_id"],
                    payload=payload,
                    signature=signature.read_bytes().hex(),
                )
            )

        self.args = dict(
            inputs,
            trust_bytes=trust,
            expected_trust_sha256=digest(trust),
            owner_bytes=decision("owner"),
            custodian_bytes=decision("custodian"),
            expected_phase="calibration",
            expected_conditions_sha256=pins["conditions"],
            expected_lab_conditions_sha256=pins["lab_conditions"],
        )
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        path = Path(self.temp.name) / "claims.db"
        db = sqlite3.connect(path)
        claims.initialize(db, "store")
        db.close()
        self.db = claims.connect(path, "store")
        self.addCleanup(self.db.close)

    def real_inputs(self, phase_v2=None):
        # Generated synthetic keys encode real-mode records solely for this test.
        args = self.args.copy()
        v2 = encoded(
            {"quality": {}, "methodology_sha256": "a" * 64, "spec_sha256": "a" * 64}
        )
        manifest = request.parse(args["manifest_bytes"])
        manifest["v2_manifest_sha256"] = phase_v2 or digest(v2)
        manifest["spec_sha256"] = "a" * 64
        args["manifest_bytes"] = encoded(manifest)
        reservation = request.parse(args["reservation_bytes"])
        reservation["manifest_sha256"] = digest(args["manifest_bytes"])
        args["reservation_bytes"] = encoded(reservation)
        record = request.parse(args["request_bytes"])
        record["manifest_sha256"] = digest(args["manifest_bytes"])
        record["reservation_sha256"] = digest(args["reservation_bytes"])
        args["request_bytes"] = encoded(record)
        trust = request.parse(args["trust_bytes"])
        trust.update(
            mode="real",
            v2_manifest_sha256=digest(v2),
            phase_manifest_sha256=record["manifest_sha256"],
            reservation_sha256=record["reservation_sha256"],
        )
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        for role in ("owner", "custodian"):
            payload = dict(
                format="release-decision-payload-v3",
                decision_id=role,
                role=role,
                action="allow",
                phase="calibration",
                request_sha256=digest(args["request_bytes"]),
                store_id="store",
                not_before_ns=0,
                expires_ns=10,
            )
            message, signature = (
                self.helper.root / "message",
                self.helper.root / "signature",
            )
            message.write_bytes(encoded(payload))
            subprocess.run(
                [
                    "/usr/bin/openssl",
                    "pkeyutl",
                    "-sign",
                    "-rawin",
                    "-inkey",
                    str(self.helper.keys[role][0]),
                    "-in",
                    str(message),
                    "-out",
                    str(signature),
                ],
                check=True,
            )
            args[role + "_bytes"] = encoded(
                dict(
                    format="release-decision-v3",
                    role=role,
                    key_id=trust[role + "_key_id"],
                    payload=payload,
                    signature=signature.read_bytes().hex(),
                )
            )
            args["expected_real_" + role + "_key_id"] = trust[role + "_key_id"]
        args["v2_manifest_bytes"] = v2
        args["scorer"] = test_plan_binding.score
        args["expected_cells"] = [("scan", "case", "load")]
        args.update(
            receipt_bytes=b"receipt",
            spec_bytes=b"spec",
            artifact_scope={
                "binaries": {"fixed-bin": "1" * 64, "candidate-bin": "2" * 64}
            },
            arm_binary_roles={
                ("scan", "case", "load"): {
                    "fixed": "fixed-bin",
                    "candidate": "candidate-bin",
                }
            },
            trusted_preflight=object(),
            trusted_checkout=object(),
        )
        return args

    def test_real_metadata_is_pinned_and_never_claims(self):
        args = self.real_inputs()
        # Signatures and request bindings are valid, but the minimal v1 plan
        # does not satisfy the frozen scorer or the complete phase manifest.
        with self.assertRaises(ValueError):
            composition.validate_real_metadata(**args)
        receipt = dict(
            revision="1" * 40,
            tree="2" * 40,
            manifest_sha256=digest(args["v2_manifest_bytes"]),
        )
        with patch.object(
            composition.scoring, "validate_phase_manifest", return_value=[]
        ), patch.object(
            composition.build_receipt, "validate_build_receipt", return_value=receipt
        ):
            with self.assertRaisesRegex(ValueError, "invalid score plan binding"):
                composition.validate_real_metadata(**args)
        for field in (
            "v2_manifest_bytes",
            "expected_real_owner_key_id",
            "expected_real_custodian_key_id",
            "owner_bytes",
            "cohort_bytes",
        ):
            changed = args.copy()
            changed[field] = b"changed" if field.endswith("bytes") else "f" * 64
            with self.subTest(field=field), self.assertRaises(ValueError):
                composition.validate_real_metadata(**changed)
        with self.assertRaises(ValueError):
            composition.validate_real_metadata(**self.real_inputs(phase_v2="f" * 64))
        changed = args.copy()
        changed["expected_trust_sha256"] = "f" * 64
        with self.assertRaises(ValueError):
            composition.validate_real_metadata(**changed)
        with self.assertRaises(authority.InvalidAuthority):
            composition.claim_synthetic(
                self.db,
                **{
                    k: v
                    for k, v in args.items()
                    if k
                    not in (
                        "v2_manifest_bytes",
                        "expected_real_owner_key_id",
                        "expected_real_custodian_key_id",
                        "scorer",
                        "expected_cells",
                        "receipt_bytes",
                        "spec_bytes",
                        "artifact_scope",
                        "arm_binary_roles",
                        "trusted_preflight",
                        "trusted_checkout",
                    )
                }
            )
        with self.assertRaises(TypeError):
            composition.claim_synthetic(self.db, expected_mode="real", **self.args)
        self.assertEqual(
            self.db.execute("SELECT count(*) FROM claims").fetchone(), (0,)
        )

    def test_real_receipt_and_role_bindings(self):
        args = self.real_inputs()
        receipt = dict(
            revision="1" * 40,
            tree="2" * 40,
            manifest_sha256=digest(args["v2_manifest_bytes"]),
        )
        plan = {
            "primary": [
                {
                    "arm_descriptor": {
                        "arms": {
                            "fixed": {"binary_sha256": "1" * 64},
                            "candidate": {"binary_sha256": "2" * 64},
                        }
                    }
                }
            ],
            "reserve": [],
        }
        with patch.object(
            composition.scoring, "validate_phase_manifest", return_value=[]
        ), patch.object(
            composition.build_receipt, "validate_build_receipt", return_value=receipt
        ) as verifier, patch.object(
            composition.scoring, "validate_score_plan", return_value=plan
        ) as validate:
            composition.validate_real_metadata(**args)
            self.assertEqual(
                verifier.call_args.args[1],
                request.parse(args["trust_bytes"])["build_receipt_sha256"],
            )
            self.assertEqual(validate.call_args.args[-1], receipt)
            changed = dict(
                args,
                arm_binary_roles={
                    ("scan", "case", "load"): {
                        "fixed": "candidate-bin",
                        "candidate": "fixed-bin",
                    }
                },
            )
            with self.assertRaisesRegex(ValueError, "arm binary role mismatch"):
                composition.validate_real_metadata(**changed)
            verifier.reset_mock()
            with self.assertRaises(ValueError):
                composition.validate_real_metadata(**dict(args, owner_bytes=b"{}"))
            verifier.assert_not_called()
            verifier.side_effect = ValueError("build receipt pin mismatch")
            with self.assertRaisesRegex(ValueError, "pin mismatch"):
                composition.validate_real_metadata(**args)

    def test_per_cell_roles_and_coverage(self):
        args = self.real_inputs()
        first = ("scan", "case", "load")
        second = ("file", "case", "load")
        manifest = request.parse(args["manifest_bytes"])
        manifest["cells"].append(dict(manifest["cells"][0], family="file"))
        args["manifest_bytes"] = encoded(manifest)
        args["expected_cells"] = [first, second]
        args["plans"] = {first: b"first", second: b"second"}
        args["artifact_scope"]["binaries"].update(
            {"file-fixed": "3" * 64, "file-candidate": "4" * 64}
        )
        args["arm_binary_roles"][second] = {
            "fixed": "file-fixed",
            "candidate": "file-candidate",
        }
        receipt = dict(
            revision="1" * 40,
            tree="2" * 40,
            manifest_sha256=digest(args["v2_manifest_bytes"]),
        )

        def plan(a, b):
            return {
                "primary": [
                    {
                        "arm_descriptor": {
                            "arms": {
                                "fixed": {"binary_sha256": a * 64},
                                "candidate": {"binary_sha256": b * 64},
                            }
                        }
                    }
                ],
                "reserve": [],
            }

        with patch.object(composition, "_check"), patch.object(
            composition.scoring, "validate_phase_manifest", return_value=[]
        ), patch.object(
            composition.build_receipt, "validate_build_receipt", return_value=receipt
        ), patch.object(
            composition.scoring,
            "validate_score_plan",
            side_effect=lambda *v: plan("1", "2") if v[5] == first else plan("3", "4"),
        ):
            composition.validate_real_metadata(**args)
            swapped = dict(args["arm_binary_roles"])
            swapped[second] = {"fixed": "file-candidate", "candidate": "file-fixed"}
            with self.assertRaisesRegex(ValueError, "arm binary role mismatch"):
                composition.validate_real_metadata(
                    **dict(args, arm_binary_roles=swapped)
                )
            reversed_roles = {
                second: args["arm_binary_roles"][second],
                first: args["arm_binary_roles"][first],
            }
            composition.validate_real_metadata(
                **dict(args, arm_binary_roles=reversed_roles)
            )
            with self.assertRaisesRegex(ValueError, "independent arm binary roles"):
                composition.validate_real_metadata(
                    **dict(args, arm_binary_roles={first: swapped[first]})
                )

    def test_validate_and_claim(self):
        self.assertIsNone(composition.validate_synthetic(**self.args))
        self.assertEqual(
            self.db.execute("SELECT count(*) FROM claims").fetchone(), (0,)
        )
        composition.claim_synthetic(self.db, **self.args)
        self.assertEqual(
            self.db.execute("SELECT is_primary FROM attempts").fetchall(), [(1,)]
        )
        with self.assertRaises(claims.Refused):
            composition.claim_synthetic(self.db, **self.args)

    def test_wrong_and_raw_stores_are_not_written(self):
        other_path = Path(self.temp.name) / "other.db"
        raw = sqlite3.connect(other_path)
        claims.initialize(raw, "other")
        raw.close()
        other = claims.connect(other_path, "other")
        try:
            with self.assertRaises(claims.Refused):
                composition.claim_synthetic(other, **self.args)
            self.assertEqual(
                other.execute("SELECT count(*) FROM claims").fetchone(), (0,)
            )
        finally:
            other.close()
        foreign = sqlite3.connect(other_path)
        try:
            with self.assertRaises(claims.Refused):
                composition.claim_synthetic(foreign, **self.args)
            self.assertEqual(
                foreign.execute("SELECT count(*) FROM claims").fetchone(), (0,)
            )
            foreign.execute("DELETE FROM synthetic_store")
            foreign.commit()
            with self.assertRaises(claims.Refused):
                composition.claim_synthetic(foreign, **self.args)
            self.assertEqual(
                foreign.execute("SELECT count(*) FROM claims").fetchone(), (0,)
            )
        finally:
            foreign.close()
        with self.assertRaises(claims.Refused):
            claims.connect(other_path, "store")

    def test_invalid_inputs_never_claim(self):
        for field in (
            "owner_bytes",
            "custodian_bytes",
            "cohort_bytes",
            "conditions_bytes",
            "request_bytes",
        ):
            args = self.args.copy()
            args[field] = b"{}"
            with self.subTest(field=field), self.assertRaises(
                (ValueError, claims.Refused)
            ):
                composition.claim_synthetic(self.db, **args)
        args = self.args.copy()
        trust = request.parse(args["trust_bytes"])
        trust["mode"] = "real"
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        with self.assertRaises(authority.InvalidAuthority):
            composition.claim_synthetic(self.db, **args)
        self.assertEqual(
            self.db.execute("SELECT count(*) FROM claims").fetchone(), (0,)
        )


if __name__ == "__main__":
    unittest.main()
