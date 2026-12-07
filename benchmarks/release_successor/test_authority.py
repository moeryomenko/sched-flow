import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

from authority import InvalidAuthority, validate_authority


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")


def digest(value):
    return hashlib.sha256(value).hexdigest()


class AuthorityTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.keys = {}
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
            self.keys[role] = (private, public)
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
        for role, (_, public) in self.keys.items():
            self.trust[role + "_public_key"] = public.hex()
            self.trust[role + "_key_id"] = digest(public)
        self.request = dict(
            format="release-request-v3",
            phase="calibration",
            store_id="store",
            manifest_sha256=h,
            build_receipt_sha256=h,
            reservation_sha256=h,
            cohort_commitment_sha256=h,
            score_plan_sha256=h,
            evidence_index_sha256=None,
            attempts=[
                dict(
                    family="scan",
                    case="case",
                    load="load",
                    slot_id="slot",
                    order="fixed-first",
                    descriptor_sha256=h,
                    effective_block_sha256=[h],
                    arms=["fixed", "candidate"],
                )
            ],
        )

    def decision(self, role, request):
        payload = dict(
            format="release-decision-payload-v3",
            decision_id=role,
            role=role,
            action="allow",
            phase="calibration",
            request_sha256=digest(request),
            store_id="store",
            not_before_ns=10,
            expires_ns=20,
        )
        message = self.root / "message"
        signature = self.root / "signature"
        message.write_bytes(encoded(payload))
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
        return encoded(
            dict(
                format="release-decision-v3",
                role=role,
                key_id=self.trust[role + "_key_id"],
                payload=payload,
                signature=signature.read_bytes().hex(),
            )
        )

    def inputs(self):
        trust, request = encoded(self.trust), encoded(self.request)
        return [
            trust,
            digest(trust),
            request,
            self.decision("owner", request),
            self.decision("custodian", request),
        ]

    def validate(self, args, **kwargs):
        return validate_authority(
            *args,
            expected_mode=kwargs.get("mode", "synthetic"),
            expected_phase=kwargs.get("phase", "calibration"),
            now_ns=kwargs.get("now", 10)
        )

    def test_signed_request_and_boundaries(self):
        args = self.inputs()
        self.assertIsNone(self.validate(args))
        for now in (9, 20):
            with self.subTest(now=now), self.assertRaises(InvalidAuthority):
                self.validate(args, now=now)
        for kwargs in ({"mode": "real"}, {"phase": "held-out"}):
            with self.subTest(kwargs=kwargs), self.assertRaises(InvalidAuthority):
                self.validate(args, **kwargs)

    def test_rejects_tampering_and_duplicate_json(self):
        args = self.inputs()
        for index, replacement in (
            (0, b"{}"),
            (2, args[2] + b" "),
            (3, args[4]),
            (4, b"{}"),
        ):
            changed = args.copy()
            changed[index] = replacement
            with self.subTest(index=index), self.assertRaises(InvalidAuthority):
                self.validate(changed)
        changed = args.copy()
        changed[2] = bytes.fromhex("7b2266223a312c2266223a327d")
        with self.assertRaises(InvalidAuthority):
            self.validate(changed)

    def test_rejects_duplicate_keys_and_invalid_signature(self):
        self.trust["custodian_public_key"] = self.trust["owner_public_key"]
        self.trust["custodian_key_id"] = self.trust["owner_key_id"]
        with self.assertRaises(InvalidAuthority):
            self.validate(self.inputs())
        self.setUp()
        args = self.inputs()
        decision = json.loads(args[3])
        decision["signature"] = "00" * 64
        args[3] = encoded(decision)
        with self.assertRaises(InvalidAuthority):
            self.validate(args)


if __name__ == "__main__":
    unittest.main()
