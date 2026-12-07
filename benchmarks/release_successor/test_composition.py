import sqlite3
import subprocess
import tempfile
import unittest
from pathlib import Path

import authority
import claims
import composition
import request
import test_authority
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
        helper.trust.update(candidate_revision=pins["revision"], candidate_tree=pins["tree"],
                            phase_manifest_sha256=pins["manifest"], reservation_sha256=pins["reservation"],
                            build_receipt_sha256=pins["build_receipt"])
        trust = encoded(helper.trust)
        def decision(role):
            payload = dict(format="release-decision-payload-v3", decision_id=role, role=role,
                           action="allow", phase="calibration", request_sha256=digest(inputs["request_bytes"]),
                           store_id="store", not_before_ns=0, expires_ns=10)
            message, signature = helper.root / "message", helper.root / "signature"
            message.write_bytes(encoded(payload))
            subprocess.run(["/usr/bin/openssl", "pkeyutl", "-sign", "-rawin", "-inkey", str(helper.keys[role][0]), "-in", str(message), "-out", str(signature)], check=True)
            return encoded(dict(format="release-decision-v3", role=role, key_id=helper.trust[role + "_key_id"], payload=payload, signature=signature.read_bytes().hex()))
        self.args = dict(inputs, trust_bytes=trust, expected_trust_sha256=digest(trust), owner_bytes=decision("owner"), custodian_bytes=decision("custodian"), expected_phase="calibration", expected_conditions_sha256=pins["conditions"])
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        path = Path(self.temp.name) / "claims.db"
        db = sqlite3.connect(path)
        claims.initialize(db, "store")
        db.close()
        self.db = claims.connect(path, "store")
        self.addCleanup(self.db.close)

    def test_validate_and_claim(self):
        self.assertIsNone(composition.validate_synthetic(**self.args))
        self.assertEqual(self.db.execute("SELECT count(*) FROM claims").fetchone(), (0,))
        composition.claim_synthetic(self.db, **self.args)
        self.assertEqual(self.db.execute("SELECT is_primary FROM attempts").fetchall(), [(1,)])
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
            self.assertEqual(other.execute("SELECT count(*) FROM claims").fetchone(), (0,))
        finally:
            other.close()
        foreign = sqlite3.connect(other_path)
        try:
            with self.assertRaises(claims.Refused):
                composition.claim_synthetic(foreign, **self.args)
            self.assertEqual(foreign.execute("SELECT count(*) FROM claims").fetchone(), (0,))
            foreign.execute("DELETE FROM synthetic_store")
            foreign.commit()
            with self.assertRaises(claims.Refused):
                composition.claim_synthetic(foreign, **self.args)
            self.assertEqual(foreign.execute("SELECT count(*) FROM claims").fetchone(), (0,))
        finally:
            foreign.close()
        with self.assertRaises(claims.Refused):
            claims.connect(other_path, "store")

    def test_invalid_inputs_never_claim(self):
        for field in ("owner_bytes", "custodian_bytes", "cohort_bytes", "conditions_bytes", "request_bytes"):
            args = self.args.copy()
            args[field] = b"{}"
            with self.subTest(field=field), self.assertRaises((ValueError, claims.Refused)):
                composition.claim_synthetic(self.db, **args)
        args = self.args.copy()
        trust = request.parse(args["trust_bytes"])
        trust["mode"] = "real"
        args["trust_bytes"] = encoded(trust)
        args["expected_trust_sha256"] = digest(args["trust_bytes"])
        with self.assertRaises(authority.InvalidAuthority):
            composition.claim_synthetic(self.db, **args)
        self.assertEqual(self.db.execute("SELECT count(*) FROM claims").fetchone(), (0,))


if __name__ == "__main__":
    unittest.main()
