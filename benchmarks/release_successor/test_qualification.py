import copy
import subprocess
import unittest

import qualification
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
        calibration['v2_manifest_sha256'] = test_authority.digest(v2)
        cal = test_authority.encoded(calibration)
        hashes = ['a' * 64] * len(self.expected)
        index = test_authority.encoded(dict(format='release-evidence-index-v3', manifest_sha256=test_authority.digest(cal),
                             entries=[dict(path=str(i), sha256=h) for i, h in enumerate(hashes)]))
        report = test_authority.encoded(dict(format='release-score-v3', manifest_sha256=test_authority.digest(cal),
                              evidence_index_sha256=test_authority.digest(index), status='inconclusive',
                              cells=[dict(family=f, case=c, load=l, status='inconclusive',
                                          report_sha256='a'*64, reasons=[]) for f, c, l in self.expected]))
        cell = calibration['cells'][0]
        qual = {k: copy.deepcopy(cell[k]) for k in ('family', 'case', 'load', 'geometry', 'controls', 'classes', 'objective')}
        qual.update(format='release-qualification-v3', required_metrics=['p99'],
                    observation_rules={'p99': dict(scope='class', source='native.latency', minimum_count=1)},
                    independence_rules=dict(scoring._INDEPENDENCE),
                    calibration_evidence_sha256=test_authority.digest(report), calibration_manifest_sha256=test_authority.digest(cal))
        q = test_authority.encoded(qual)
        held = copy.deepcopy(calibration)
        held['format'] = 'release-manifest-v3'
        for item in held['cells']:
            item['qualification_sha256'] = test_authority.digest(q)
        held = test_authority.encoded(held)
        self.trust.update(phase='held-out', phase_manifest_sha256=test_authority.digest(held), v2_manifest_sha256=test_authority.digest(v2))
        trust = test_authority.encoded(self.trust)
        req = test_authority.encoded(dict(format='release-qualification-request-v3', qualification_sha256=test_authority.digest(q),
                           candidate_revision=self.trust['candidate_revision'], candidate_tree=self.trust['candidate_tree'], store_id='store'))
        self.args = dict(trust_bytes=trust, expected_trust_sha256=test_authority.digest(trust), expected_mode='synthetic', now_ns=10,
                         request_bytes=req, owner_bytes=self.sign('owner', req), custodian_bytes=self.sign('custodian', req),
                         qualification_bytes=q, heldout_manifest_bytes=held, calibration_manifest_bytes=cal,
                         calibration_report_bytes=report, calibration_index_bytes=index, calibration_descriptor_sha256s=hashes,
                         v2_manifest_bytes=v2, expected_cells=self.expected, cell_identity=self.expected[0])

    def sign(self, role, req):
        payload = dict(format='release-decision-payload-v3', decision_id=role, role=role, action='allow', phase='qualification',
                       request_sha256=test_authority.digest(req), store_id='store', not_before_ns=10, expires_ns=20)
        message, signature = self.root / 'message', self.root / 'signature'
        message.write_bytes(test_authority.encoded(payload))
        subprocess.run(['/usr/bin/openssl', 'pkeyutl', '-sign', '-rawin', '-inkey', str(self.keys[role][0]), '-in', str(message), '-out', str(signature)], check=True)
        return test_authority.encoded(dict(format='release-decision-v3', role=role, key_id=self.trust[role + '_key_id'], payload=payload, signature=signature.read_bytes().hex()))

    def test_binding_and_tampering(self):
        self.assertIsNone(qualification.validate(**self.args))
        for key in ('request_bytes', 'owner_bytes', 'custodian_bytes', 'qualification_bytes', 'heldout_manifest_bytes',
                    'calibration_manifest_bytes', 'calibration_report_bytes', 'calibration_index_bytes', 'v2_manifest_bytes'):
            changed = dict(self.args, **{key: b'{}' if key in ('owner_bytes', 'custodian_bytes') else self.args[key] + b' '})
            with self.subTest(key=key), self.assertRaises(ValueError):
                qualification.validate(**changed)
        for key, value in (('cell_identity', self.expected[1]), ('calibration_descriptor_sha256s', ['b'*64] * len(self.expected)),
                           ('expected_cells', list(reversed(self.expected))), ('now_ns', 20)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                qualification.validate(**dict(self.args, **{key: value}))


if __name__ == '__main__':
    unittest.main()
