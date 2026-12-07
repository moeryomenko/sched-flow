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

    def test_strict_json(self):
        for data in (b'\xff', b'{"format":"release-inputs-v3","objects":[],"objects":[]}', b'{"format":"release-inputs-v3","objects":[],"x":NaN}'):
            with self.assertRaises(ValueError): r.RoleResolver(self.fd, data, max_map_bytes=1000, max_file_bytes=1, max_total_bytes=1)


if __name__ == '__main__': unittest.main()
