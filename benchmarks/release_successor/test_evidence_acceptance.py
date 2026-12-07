import json
import subprocess
import tempfile
import unittest
from pathlib import Path

import evidence_acceptance
from test_authority import encoded, digest


class EvidenceAcceptanceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.keys = {}
        h = 'a' * 64
        self.trust = dict(format='release-trust-v3', mode='synthetic', store_id='store',
                          candidate_revision='b' * 40, candidate_tree='c' * 40,
                          v2_manifest_sha256=h, v2_preflight_sha256=h,
                          phase='calibration', phase_manifest_sha256=h,
                          build_receipt_sha256=h, reservation_sha256=h)
        for role in ('owner', 'custodian'):
            private = self.root / role
            subprocess.run(['/usr/bin/openssl', 'genpkey', '-algorithm', 'ED25519', '-out', str(private)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            public = subprocess.check_output(['/usr/bin/openssl', 'pkey', '-in', str(private), '-pubout', '-outform', 'DER'])[-32:]
            self.keys[role] = private
            self.trust[role + '_public_key'] = public.hex()
            self.trust[role + '_key_id'] = digest(public)

    def signed(self, role, request, store='store'):
        payload = dict(format='release-decision-payload-v3', decision_id=role, role=role,
                       action='allow', phase='evidence-acceptance', request_sha256=digest(request),
                       store_id=store, not_before_ns=10, expires_ns=20)
        message, signature = self.root / 'message', self.root / 'signature'
        message.write_bytes(encoded(payload))
        subprocess.run(['/usr/bin/openssl', 'pkeyutl', '-sign', '-rawin', '-inkey', str(self.keys[role]), '-in', str(message), '-out', str(signature)], check=True)
        return encoded(dict(format='release-decision-v3', role=role, key_id=self.trust[role + '_key_id'], payload=payload, signature=signature.read_bytes().hex()))

    def inputs(self, phase):
        h = 'a' * 64
        self.trust['phase'] = phase
        manifest = encoded(dict(format='release-calibration-manifest-v3' if phase == 'calibration' else 'release-manifest-v3', candidate_revision=self.trust['candidate_revision'], candidate_tree=self.trust['candidate_tree'], v2_manifest_sha256=h, cells=[{}]))
        self.trust['phase_manifest_sha256'] = digest(manifest)
        original = encoded(dict(format='release-request-v3', phase=phase, store_id='store', manifest_sha256=digest(manifest), build_receipt_sha256=h, reservation_sha256=h, cohort_commitment_sha256=h, score_plan_sha256=h, evidence_index_sha256=None, attempts=[]))
        index = encoded(dict(format='release-evidence-index-v3', manifest_sha256=digest(manifest), entries=[dict(path='descriptor', sha256=h)]))
        acceptance = encoded(dict(format='release-evidence-acceptance-request-v3', request_sha256=digest(original), evidence_index_sha256=digest(index), store_id='store'))
        trust = encoded(self.trust)
        return dict(trust_bytes=trust, expected_trust_sha256=digest(trust), expected_mode='synthetic', expected_phase=phase, now_ns=10, original_request_bytes=original, expected_original_request_sha256=digest(original), phase_manifest_bytes=manifest, acceptance_request_bytes=acceptance, owner_bytes=self.signed('owner', acceptance), custodian_bytes=self.signed('custodian', acceptance), evidence_index_bytes=index, descriptor_sha256s=[h])

    def resign(self, args, acceptance):
        args.update(acceptance_request_bytes=acceptance, owner_bytes=self.signed('owner', acceptance), custodian_bytes=self.signed('custodian', acceptance))

    def test_valid_both_phases_and_reuse(self):
        for phase in ('calibration', 'held-out'):
            args = self.inputs(phase)
            self.assertIsNone(evidence_acceptance.validate(**args))
            self.assertIsNone(evidence_acceptance.validate(**args))

    def test_signed_mismatches_and_independent_pins(self):
        args = self.inputs('calibration')
        for key, value in (('expected_phase', 'held-out'), ('expected_original_request_sha256', 'f' * 64), ('descriptor_sha256s', ['f' * 64]), ('now_ns', 20), ('phase_manifest_bytes', args['phase_manifest_bytes'] + b' '), ('evidence_index_bytes', args['evidence_index_bytes'] + b' '), ('owner_bytes', args['custodian_bytes'])):
            with self.subTest(key=key), self.assertRaises(ValueError):
                evidence_acceptance.validate(**dict(args, **{key: value}))
        for key in ('request_sha256', 'evidence_index_sha256', 'store_id'):
            changed = dict(args)
            acceptance = json.loads(args['acceptance_request_bytes'])
            acceptance[key] = 'other' if key == 'store_id' else 'f' * 64
            self.resign(changed, encoded(acceptance))
            with self.subTest(signed_mismatch=key), self.assertRaises(ValueError):
                evidence_acceptance.validate(**changed)
        changed = dict(args)
        trust = json.loads(args['trust_bytes'])
        trust['v2_manifest_sha256'] = 'f' * 64
        changed['trust_bytes'] = encoded(trust)
        changed['expected_trust_sha256'] = digest(changed['trust_bytes'])
        with self.assertRaises(ValueError):
            evidence_acceptance.validate(**changed)
        changed = dict(args)
        original = json.loads(args['original_request_bytes'])
        original['phase'] = 'held-out'
        changed['original_request_bytes'] = encoded(original)
        changed['expected_original_request_sha256'] = digest(changed['original_request_bytes'])
        acceptance = json.loads(args['acceptance_request_bytes'])
        acceptance['request_sha256'] = changed['expected_original_request_sha256']
        self.resign(changed, encoded(acceptance))
        with self.assertRaises(ValueError):
            evidence_acceptance.validate(**changed)


if __name__ == '__main__':
    unittest.main()
