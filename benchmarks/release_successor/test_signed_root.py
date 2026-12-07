import json
import os
import subprocess
import unittest

import role_resolution as r
from test_authority import AuthorityTests, digest, encoded


class SignedRootTests(AuthorityTests):
    def signed(self, role, request, phase):
        payload = dict(
            format="release-decision-payload-v3",
            decision_id=role,
            role=role,
            action="allow",
            phase=phase,
            request_sha256=digest(request),
            store_id="store",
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

    def load(self, phase, request, *, cell=None, mutate=None, mode="synthetic", now=10):
        if phase == "qualification":
            roles = [
                r.cell_role(k, *cell)
                for k in (
                    "qualification-request",
                    "qualification-owner-decision",
                    "qualification-custodian-decision",
                )
            ]
        elif phase == "evidence-acceptance":
            roles = [
                "evidence-acceptance-request",
                "evidence-owner-decision",
                "evidence-custodian-decision",
            ]
        else:
            roles = ["request", "owner-decision", "custodian-decision"]
        data = [
            request,
            self.signed("owner", request, phase),
            self.signed("custodian", request, phase),
        ]
        if mutate:
            mutate(roles, data)
        entries = []
        for i, (role, value) in enumerate(zip(roles, data)):
            (self.root / str(i)).write_bytes(value)
            entries.append(dict(role=role, sha256=digest(value), path=str(i)))
        map_bytes = encoded(dict(format="release-inputs-v3", objects=entries))
        fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        try:
            resolver = r.RoleResolver(
                fd,
                map_bytes,
                max_map_bytes=10000,
                max_file_bytes=10000,
                max_total_bytes=30000,
            )
            trust = encoded(self.trust)
            return resolver.load_signed_root(
                trust,
                digest(trust),
                expected_mode=mode,
                expected_phase=phase,
                now_ns=now,
                cell=cell,
            )
        finally:
            os.close(fd)

    def test_all_fixed_triplets(self):
        requests = [
            ("calibration", encoded(self.request), None),
            (
                "qualification",
                encoded(
                    dict(
                        format="release-qualification-request-v3",
                        qualification_sha256="a" * 64,
                        candidate_revision=self.trust["candidate_revision"],
                        candidate_tree=self.trust["candidate_tree"],
                        store_id="store",
                    )
                ),
                ("scan", "case", "load"),
            ),
            (
                "evidence-acceptance",
                encoded(
                    dict(
                        format="release-evidence-acceptance-request-v3",
                        request_sha256="a" * 64,
                        evidence_index_sha256="b" * 64,
                        store_id="store",
                    )
                ),
                None,
            ),
        ]
        for phase, request, cell in requests:
            with self.subTest(phase=phase):
                result = self.load(phase, request, cell=cell)
                self.assertEqual(result[0], request)
                self.assertTrue(all(isinstance(x, bytes) for x in result))

    def test_rejects_repin_and_bad_decisions(self):
        request = encoded(self.request)

        def swap(roles, data):
            data[1], data[2] = data[2], data[1]

        def malformed(roles, data):
            data[1] = b"{}"

        def repin(roles, data):
            data[0] += b" "

        def missing(roles, data):
            roles[1] = "spec"

        for mutation in (swap, malformed, repin, missing):
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                self.load("calibration", request, mutate=mutation)
        for kwargs in (dict(mode="real"), dict(now=20)):
            with self.assertRaises(ValueError):
                self.load("calibration", request, **kwargs)


if __name__ == "__main__":
    unittest.main()
