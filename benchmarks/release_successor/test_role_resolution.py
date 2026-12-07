import concurrent.futures
import hashlib
import json
import os
import tempfile
import unittest
from pathlib import Path
import role_resolution as r


class Tests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / 'file').write_bytes(b'abc')
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)
        self.pin = hashlib.sha256(b'abc').hexdigest()
        self.entry = dict(role='spec', sha256=self.pin, path='file')

    def resolver(self, entries=None, file=3, total=6, map_limit=10000):
        data = json.dumps(dict(format='release-inputs-v3', objects=entries if entries is not None else [self.entry])).encode()
        return r.RoleResolver(self.fd, data, max_map_bytes=map_limit, max_file_bytes=file, max_total_bytes=total)

    def test_replay_inputs_bind_receipts_and_roles(self):
        from test_plan_binding import native_plan, score
        plan, cell, build = native_plan("calibration")
        plan_bytes = json.dumps(plan).encode()
        plan_pin = hashlib.sha256(plan_bytes).hexdigest()
        cell["score_plan_sha256"] = plan_pin
        identity = (cell["family"], cell["case"], cell["load"])
        receipts = {"format": "paired-score-receipts-v1", "plan_sha256": plan_pin, "pairs": {}}

        def resolve(receipts, swap=False, descriptor_changes=None):
            raw = json.dumps(receipts).encode()
            receipt_pin = hashlib.sha256(raw).hexdigest()
            (self.root / "plan").write_bytes(plan_bytes)
            (self.root / "receipts").write_bytes(raw)
            entries = [dict(role=r.cell_role("score-plan", *identity), sha256=plan_pin,
                            path="receipts" if swap else "plan"),
                       dict(role=r.cell_role("receipts", *identity), sha256=receipt_pin,
                            path="plan" if swap else "receipts")]
            descriptor = dict(format="release-evidence-v3", family=identity[0],
                              case=identity[1], load=identity[2], phase="calibration",
                              score_plan_sha256=plan_pin, receipts_sha256=receipt_pin,
                              manifest_sha256="a" * 64)
            descriptor.update(descriptor_changes or {})
            resolver = self.resolver(entries, file=1000000, total=2000000)
            return resolver.resolve_replay_inputs(
                scorer=score, descriptor_bytes=json.dumps(descriptor).encode(),
                cell=cell, phase="calibration", expected_cell=identity,
                manifest_sha256="a" * 64, build=build)

        result = resolve(receipts)
        self.assertEqual(result[0], plan_bytes)
        self.assertEqual(json.loads(result[1]), receipts)
        with self.assertRaises(ValueError):
            resolve(dict(receipts, plan_sha256="f" * 64))
        with self.assertRaises(ValueError):
            resolve(receipts, swap=True)
        with self.assertRaises(ValueError):
            resolve(receipts, descriptor_changes={"phase": "held-out"})
        with self.assertRaises(ValueError):
            resolve(receipts, descriptor_changes={"score_plan_sha256": "f" * 64})
        with self.assertRaises(ValueError):
            resolve(receipts, descriptor_changes={"manifest_sha256": "b" * 64})

    def test_pins_and_bounds(self):
        obj = self.resolver()
        obj.require_roles(['spec'])
        with self.assertRaises(ValueError): obj.read('spec', 'a' * 64)
        result = obj.read('spec', self.pin)
        (self.root / 'file').write_bytes(b'xyz')
        self.assertEqual(result, b'abc')
        with self.assertRaises(ValueError): obj.read('spec', self.pin)
        (self.root / 'file').write_bytes(b'abc')
        obj.read('spec', self.pin)
        with self.assertRaises(ValueError): obj.read('spec', self.pin)
        with self.assertRaises(ValueError): self.resolver(file=2).read('spec', self.pin)
        with self.assertRaises(ValueError): self.resolver(map_limit=1)

    def test_concurrent_reads_share_budget(self):
        obj = self.resolver(total=3)
        def read():
            try:
                return obj.read('spec', self.pin)
            except ValueError:
                return None
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            results = list(pool.map(lambda _: read(), range(2)))
        self.assertEqual(results.count(b'abc'), 1)
        self.assertEqual(results.count(None), 1)

    def test_paths(self):
        (self.root / 'link').symlink_to('file')
        for path in ('../file', '/etc/passwd', 'link', 'a//b', './file', 'bad\x00path'):
            with self.subTest(path=path), self.assertRaises((ValueError, OSError)):
                self.resolver([{**self.entry, 'path': path}]).read('spec', self.pin)

    def test_roles(self):
        for expected in ([], ['spec', 'request'], ['spec', 'spec']):
            with self.assertRaises(ValueError): self.resolver().require_roles(expected)
        for entries in ([self.entry, self.entry], [{**self.entry, 'other': 1}], [{**self.entry, 'role': 'unknown'}], [{**self.entry, 'sha256': 'A' * 64}]):
            with self.assertRaises(ValueError): self.resolver(entries)
        for name in ('reservation-conditions', 'cohort', 'score-plan-index'):
            self.resolver([{**self.entry, 'role': name}]).require_roles([name])
        role = r.cell_role('score-plan', 'mixed', 'é/a', 'x/y')
        self.assertEqual(role, 'score-plan/6d69786564/c3a92f61/782f79')
        self.resolver([{**self.entry, 'role': role}]).require_roles([role])
        for role in ('score-plan/AA/61/62', 'score-plan/ff/61/62', 'score-plan/61/62/', 'score-plan/61/62/63/64'):
            with self.assertRaises(ValueError): self.resolver([{**self.entry, 'role': role}])

    def test_phase_role_coverage(self):
        cells = [("family", "é/a", "e\u0301"), ("other", "case", "load")]
        roots = {"v2-manifest", "v2-preflight", "phase-manifest", "methodology",
                 "spec", "build-receipt", "reservation", "reservation-conditions",
                 "cohort", "score-plan-index", "request", "owner-decision",
                 "custodian-decision"}
        held = {"qualification", "qualification-request", "qualification-owner-decision",
                "qualification-custodian-decision", "calibration-report", "calibration-manifest"}
        post_roots = {"matrix-score", "evidence-index", "evidence-acceptance-request",
                      "evidence-owner-decision", "evidence-custodian-decision"}
        for phase in ("calibration", "held-out"):
            for scope in ("pre-capture", "post-capture"):
                with self.subTest(phase=phase, scope=scope):
                    kinds = {"score-plan"} | (held if phase == "held-out" else set())
                    if scope == "post-capture":
                        kinds |= {"evidence", "receipts", "score-report"}
                    expected = roots | (post_roots if scope == "post-capture" else set())
                    expected |= {r.cell_role(kind, *cell) for kind in kinds for cell in cells}
                    self.assertEqual(set(r.required_phase_roles(phase, scope, cells)), expected)
                    self.assertIn("score-plan/66616d696c79/c3a92f61/65cc81", expected)
                    entries = [dict(role=role, sha256=self.pin, path="nonexistent") for role in expected]
                    self.resolver(entries).require_phase_roles(phase=phase, scope=scope, cells=cells)
                    with self.assertRaises(ValueError):
                        self.resolver(entries[:-1]).require_phase_roles(phase=phase, scope=scope, cells=cells)
                    extra = "matrix-score" if scope == "pre-capture" else r.cell_role("score-plan", "extra", "c", "l")
                    with self.assertRaises(ValueError):
                        self.resolver(entries + [dict(role=extra, sha256=self.pin, path="nonexistent")]).require_phase_roles(phase=phase, scope=scope, cells=cells)
                    with self.assertRaises(ValueError):
                        self.resolver(entries + [dict(entries[0], sha256="f" * 64)])
        for phase, scope, selected in (("unknown", "pre-capture", cells),
                                       ("held-out", "unknown", cells),
                                       ("held-out", "pre-capture", []),
                                       ("held-out", "pre-capture", [cells[0], cells[0]]),
                                       ("held-out", "pre-capture", [("a", "b", "\ud800")])):
            with self.assertRaises(ValueError):
                r.required_phase_roles(phase, scope, selected)

    def test_strict_json(self):
        for data in (b'\xff', b'{"format":"release-inputs-v3","objects":[],"objects":[]}', b'{"format":"release-inputs-v3","objects":[],"x":NaN}'):
            with self.assertRaises(ValueError): r.RoleResolver(self.fd, data, max_map_bytes=1000, max_file_bytes=1, max_total_bytes=1)


if __name__ == '__main__': unittest.main()
