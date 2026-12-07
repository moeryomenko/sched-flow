import concurrent.futures
import hashlib
import json
import os
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path
import role_resolution as r


class Tests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "file").write_bytes(b"abc")
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)
        self.pin = hashlib.sha256(b"abc").hexdigest()
        self.entry = dict(role="spec", sha256=self.pin, path="file")

    def resolver(self, entries=None, file=3, total=6, map_limit=10000):
        data = json.dumps(
            dict(
                format="release-inputs-v3",
                objects=entries if entries is not None else [self.entry],
            )
        ).encode()
        return r.RoleResolver(
            self.fd,
            data,
            max_map_bytes=map_limit,
            max_file_bytes=file,
            max_total_bytes=total,
        )

    def test_replay_inputs_bind_receipts_and_roles(self):
        from test_plan_binding import native_plan, score

        plan, cell, build = native_plan("calibration")
        plan_bytes = json.dumps(plan).encode()
        plan_pin = hashlib.sha256(plan_bytes).hexdigest()
        cell["score_plan_sha256"] = plan_pin
        identity = (cell["family"], cell["case"], cell["load"])
        receipts = {
            "format": "paired-score-receipts-v1",
            "plan_sha256": plan_pin,
            "pairs": {},
        }

        def resolve(receipts, swap=False, descriptor_changes=None):
            raw = json.dumps(receipts).encode()
            receipt_pin = hashlib.sha256(raw).hexdigest()
            (self.root / "plan").write_bytes(plan_bytes)
            (self.root / "receipts").write_bytes(raw)
            entries = [
                dict(
                    role=r.cell_role("score-plan", *identity),
                    sha256=plan_pin,
                    path="receipts" if swap else "plan",
                ),
                dict(
                    role=r.cell_role("receipts", *identity),
                    sha256=receipt_pin,
                    path="plan" if swap else "receipts",
                ),
            ]
            descriptor = dict(
                format="release-evidence-v3",
                family=identity[0],
                case=identity[1],
                load=identity[2],
                phase="calibration",
                score_plan_sha256=plan_pin,
                receipts_sha256=receipt_pin,
                manifest_sha256="a" * 64,
            )
            descriptor.update(descriptor_changes or {})
            resolver = self.resolver(entries, file=1000000, total=2000000)
            return resolver.resolve_replay_inputs(
                scorer=score,
                descriptor_bytes=json.dumps(descriptor).encode(),
                cell=cell,
                phase="calibration",
                expected_cell=identity,
                manifest_sha256="a" * 64,
                build=build,
            )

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

    def test_pre_capture_resolves_signed_metadata_only(self):
        import authority
        import composition
        import test_composition

        helper = test_composition.CompositionTests(
            "test_real_metadata_is_pinned_and_never_claims"
        )
        helper.setUp()
        self.addCleanup(helper.doCleanups)
        args = helper.real_inputs()
        trust = json.loads(args["trust_bytes"])
        manifest = json.loads(args["manifest_bytes"])
        signed = json.loads(args["request_bytes"])
        # Fixture manifest pins placeholder spec and methodology digests.
        manifest["spec_sha256"] = self.pin
        manifest["methodology_sha256"] = self.pin
        args["manifest_bytes"] = json.dumps(manifest).encode()
        trust["phase_manifest_sha256"] = hashlib.sha256(
            args["manifest_bytes"]
        ).hexdigest()
        trust["v2_preflight_sha256"] = self.pin
        args["trust_bytes"] = json.dumps(trust).encode()
        cells = args["expected_cells"]
        content = {
            "v2-manifest": args["v2_manifest_bytes"],
            "v2-preflight": b"abc",
            "phase-manifest": args["manifest_bytes"],
            "methodology": b"abc",
            "spec": b"abc",
            "build-receipt": args["receipt_bytes"],
            "reservation": args["reservation_bytes"],
            "reservation-conditions": args["conditions_bytes"],
            "lab-conditions": args["lab_conditions_bytes"],
            "cohort": args["cohort_bytes"],
            "score-plan-index": args["index_bytes"],
            "request": args["request_bytes"],
            "owner-decision": args["owner_bytes"],
            "custodian-decision": args["custodian_bytes"],
            r.cell_role("score-plan", *cells[0]): args["plans"][cells[0]],
        }
        # Use a transport fixture with trust pins matching its exact bytes.
        trust["v2_manifest_sha256"] = hashlib.sha256(content["v2-manifest"]).hexdigest()
        trust["build_receipt_sha256"] = hashlib.sha256(
            content["build-receipt"]
        ).hexdigest()
        trust["reservation_sha256"] = hashlib.sha256(content["reservation"]).hexdigest()
        signed["cohort_commitment_sha256"] = hashlib.sha256(
            content["cohort"]
        ).hexdigest()
        signed["score_plan_sha256"] = hashlib.sha256(
            content["score-plan-index"]
        ).hexdigest()
        content["request"] = json.dumps(signed).encode()
        entries = []
        for number, (role, data) in enumerate(content.items()):
            path = f"object-{number}"
            (self.root / path).write_bytes(data)
            entries.append(
                dict(role=role, path=path, sha256=hashlib.sha256(data).hexdigest())
            )
        obj = self.resolver(entries, file=1000000, total=10000000)
        call = dict(
            trust_bytes=json.dumps(trust).encode(),
            expected_trust_sha256="f" * 64,
            expected_phase="calibration",
            now_ns=5,
            expected_cells=cells,
            expected_conditions_sha256=hashlib.sha256(
                content["reservation-conditions"]
            ).hexdigest(),
            expected_lab_conditions_sha256=hashlib.sha256(
                content["lab-conditions"]
            ).hexdigest(),
            effective_blocks=args["effective_blocks"],
            expected_real_owner_key_id="1" * 64,
            expected_real_custodian_key_id="2" * 64,
            scorer=args["scorer"],
            artifact_scope=args["artifact_scope"],
            arm_binary_roles=args["arm_binary_roles"],
            trusted_preflight=object(),
            trusted_checkout=object(),
        )
        # Signature and downstream validator are separately covered with real keys.
        with patch.object(
            obj,
            "load_signed_root",
            return_value=(content["request"], b"owner", b"custodian"),
        ), patch.object(
            r.scoring, "validate_phase_manifest", return_value=[]
        ), patch.object(
            composition, "validate_real_metadata"
        ) as validate:
            obj.validate_pre_capture_metadata(**call)
            self.assertEqual(validate.call_args.kwargs["plans"], args["plans"])
            self.assertEqual(
                validate.call_args.kwargs["cohort_bytes"], content["cohort"]
            )
            changed = dict(call, expected_conditions_sha256="f" * 64)
            with self.assertRaises(ValueError):
                obj.validate_pre_capture_metadata(**changed)
            validate.assert_called_once()
        obj = self.resolver(entries, file=1000000, total=10000000)
        with patch.object(
            obj,
            "load_signed_root",
            return_value=(content["request"], b"owner", b"custodian"),
        ), patch.object(
            r.scoring, "validate_phase_manifest", return_value=["invalid"]
        ), patch.object(
            obj, "read", wraps=obj.read
        ) as reads:
            with self.assertRaisesRegex(ValueError, "invalid phase manifest"):
                obj.validate_pre_capture_metadata(**call)
            self.assertEqual(
                [item.args[0] for item in reads.call_args_list],
                ["phase-manifest", "v2-manifest"],
            )
        extra = entries + [dict(role="matrix-score", path="file", sha256=self.pin)]
        with self.assertRaises(ValueError):
            self.resolver(
                extra, file=1000000, total=10000000
            ).validate_pre_capture_metadata(**call)

    def test_pins_and_bounds(self):
        obj = self.resolver()
        obj.require_roles(["spec"])
        with self.assertRaises(ValueError):
            obj.read("spec", "a" * 64)
        result = obj.read("spec", self.pin)
        (self.root / "file").write_bytes(b"xyz")
        self.assertEqual(result, b"abc")
        with self.assertRaises(ValueError):
            obj.read("spec", self.pin)
        (self.root / "file").write_bytes(b"abc")
        with self.assertRaises(ValueError):
            obj.read("spec", self.pin)
        fresh = self.resolver()
        self.assertEqual(fresh.read("spec", self.pin), b"abc")
        self.assertEqual(fresh.read("spec", self.pin), b"abc")
        with self.assertRaises(ValueError):
            fresh.read("spec", self.pin)
        with self.assertRaises(ValueError):
            self.resolver(file=2).read("spec", self.pin)
        with self.assertRaises(ValueError):
            self.resolver(map_limit=1)

    def test_concurrent_reads_share_budget(self):
        obj = self.resolver(total=3)

        def read():
            try:
                return obj.read("spec", self.pin)
            except ValueError:
                return None

        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            results = list(pool.map(lambda _: read(), range(2)))
        self.assertEqual(results.count(b"abc"), 1)
        self.assertEqual(results.count(None), 1)

    def test_paths(self):
        (self.root / "link").symlink_to("file")
        for path in ("../file", "/etc/passwd", "link", "a//b", "./file", "bad\x00path"):
            with self.subTest(path=path), self.assertRaises((ValueError, OSError)):
                self.resolver([{**self.entry, "path": path}]).read("spec", self.pin)

    def test_roles(self):
        for expected in ([], ["spec", "request"], ["spec", "spec"]):
            with self.assertRaises(ValueError):
                self.resolver().require_roles(expected)
        for entries in (
            [self.entry, self.entry],
            [{**self.entry, "other": 1}],
            [{**self.entry, "role": "unknown"}],
            [{**self.entry, "sha256": "A" * 64}],
        ):
            with self.assertRaises(ValueError):
                self.resolver(entries)
        for name in ("reservation-conditions", "cohort", "score-plan-index"):
            self.resolver([{**self.entry, "role": name}]).require_roles([name])
        role = r.cell_role("score-plan", "mixed", "é/a", "x/y")
        self.assertEqual(role, "score-plan/6d69786564/c3a92f61/782f79")
        self.resolver([{**self.entry, "role": role}]).require_roles([role])
        for role in (
            "score-plan/AA/61/62",
            "score-plan/ff/61/62",
            "score-plan/61/62/",
            "score-plan/61/62/63/64",
        ):
            with self.assertRaises(ValueError):
                self.resolver([{**self.entry, "role": role}])

    def test_phase_role_coverage(self):
        cells = [("family", "é/a", "e\u0301"), ("other", "case", "load")]
        roots = {
            "v2-manifest",
            "v2-preflight",
            "phase-manifest",
            "methodology",
            "spec",
            "build-receipt",
            "reservation",
            "reservation-conditions",
            "lab-conditions",
            "cohort",
            "score-plan-index",
            "request",
            "owner-decision",
            "custodian-decision",
        }
        held = {
            "qualification",
            "qualification-request",
            "qualification-owner-decision",
            "qualification-custodian-decision",
            "calibration-report",
            "calibration-manifest",
        }
        post_roots = {
            "matrix-score",
            "evidence-index",
            "evidence-acceptance-request",
            "evidence-owner-decision",
            "evidence-custodian-decision",
        }
        for phase in ("calibration", "held-out"):
            for scope in ("pre-capture", "post-capture"):
                with self.subTest(phase=phase, scope=scope):
                    kinds = {"score-plan"} | (held if phase == "held-out" else set())
                    if scope == "post-capture":
                        kinds |= {"evidence", "receipts", "score-report"}
                    expected = roots | (
                        post_roots if scope == "post-capture" else set()
                    )
                    expected |= {
                        r.cell_role(kind, *cell) for kind in kinds for cell in cells
                    }
                    self.assertEqual(
                        set(r.required_phase_roles(phase, scope, cells)), expected
                    )
                    self.assertIn("score-plan/66616d696c79/c3a92f61/65cc81", expected)
                    entries = [
                        dict(role=role, sha256=self.pin, path="nonexistent")
                        for role in expected
                    ]
                    self.resolver(entries).require_phase_roles(
                        phase=phase, scope=scope, cells=cells
                    )
                    with self.assertRaises(ValueError):
                        self.resolver(entries[:-1]).require_phase_roles(
                            phase=phase, scope=scope, cells=cells
                        )
                    extra = (
                        "matrix-score"
                        if scope == "pre-capture"
                        else r.cell_role("score-plan", "extra", "c", "l")
                    )
                    with self.assertRaises(ValueError):
                        self.resolver(
                            entries
                            + [dict(role=extra, sha256=self.pin, path="nonexistent")]
                        ).require_phase_roles(phase=phase, scope=scope, cells=cells)
                    with self.assertRaises(ValueError):
                        self.resolver(entries + [dict(entries[0], sha256="f" * 64)])
        for phase, scope, selected in (
            ("unknown", "pre-capture", cells),
            ("held-out", "unknown", cells),
            ("held-out", "pre-capture", []),
            ("held-out", "pre-capture", [cells[0], cells[0]]),
            ("held-out", "pre-capture", [("a", "b", "\ud800")]),
        ):
            with self.assertRaises(ValueError):
                r.required_phase_roles(phase, scope, selected)

    def test_strict_json(self):
        for data in (
            b"\xff",
            b'{"format":"release-inputs-v3","objects":[],"objects":[]}',
            b'{"format":"release-inputs-v3","objects":[],"x":NaN}',
        ):
            with self.assertRaises(ValueError):
                r.RoleResolver(
                    self.fd,
                    data,
                    max_map_bytes=1000,
                    max_file_bytes=1,
                    max_total_bytes=1,
                )


if __name__ == "__main__":
    unittest.main()
