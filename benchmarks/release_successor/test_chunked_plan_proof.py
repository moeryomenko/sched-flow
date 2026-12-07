import copy
import hashlib
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import chunked_plan_proof
import native_geometry
import pressure_arm
import request
import shutdown_input


def project_pressure(root, block):
    trace = block["trace"]
    if pressure_arm._controls(trace, "shutdown", root["cell"][2]) != root["controls"]:
        raise ValueError("committed controls mismatch")
    return pressure_arm._project(root, block)


from test_pressure_arm import data


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


class ChunkedPlanProofTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.path = Path(temp.name)
        self.fd = os.open(self.path, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.fd)
        self.plan, self.limits, *_ = data("shutdown")
        self.bounds = dict(
            root_bytes=1_000_000,
            chunk_bytes=1_000_000,
            total_bytes=100_000_000,
            max_chunks=10000,
            max_records=100000,
        )
        self.scratch = dict(directory=temp.name, max_bytes=32 * 1024 * 1024)

    def root(self, blocks=1, phase="calibration", case="case", base=0, chunk_size=1):
        plan = copy.deepcopy(self.plan)
        plan["phase"] = phase
        plan["cell"][1] = case
        plan["geometry"]["blocks"] = blocks
        n = 6 if phase == "calibration" else 18
        root = dict(
            format="successor-synthetic-chunked-plan-v1",
            phase=phase,
            cell=plan["cell"],
            geometry=plan["geometry"],
            classes=["work"],
            objective="diagnostic",
            controls=dict(
                load="nominal",
                cutoff_ns=72000000,
                seal_coordinate=7,
                timeout_control=False,
            ),
            slots=[],
        )
        for i in range(n):
            slot = dict(
                id=f"s{i}",
                coordinate=i,
                order="fixed-first" if i % 2 == 0 else "candidate-first",
                chunks=[],
            )
            for start in range(0, blocks, chunk_size):
                values = [
                    dict(
                        trace=shutdown_input.make_input(
                            "nominal", 72000000, 7, False, base + i * blocks + j
                        )
                    )
                    for j in range(start, min(start + chunk_size, blocks))
                ]
                chunk = dict(
                    format="successor-synthetic-plan-chunk-v1",
                    phase=phase,
                    cell=plan["cell"],
                    slot=slot["id"],
                    coordinate=i,
                    start=start,
                    blocks=values,
                )
                raw = request.canonical(chunk)
                name = f"{phase}-{case}-{i}-{start}"
                (self.path / name).write_bytes(raw)
                slot["chunks"].append(
                    dict(start=start, count=len(values), path=name, sha256=digest(raw))
                )
            root["slots"].append(slot)
        limits = copy.deepcopy(self.limits)
        for k in ("blocks", "offers", "duration_ns", "file_bytes", "record_bytes"):
            limits[k] *= blocks * (3 if phase == "held-out" else 1)
        return root, limits

    def prove(self, roots, limits, project=project_pressure, bounds=None, scratch=None):
        raws = [request.canonical(r) for r in roots]
        keys = [(r["phase"], *r["cell"]) for r in roots]
        return chunked_plan_proof.prove(
            self.fd,
            raws,
            keys,
            dict(zip(keys, map(digest, raws))),
            dict(zip(keys, limits)),
            bounds or self.bounds,
            scratch=scratch or self.scratch,
            project=project,
        )

    def test_parity_and_heldout_coordinates(self):
        root, limits = self.root(blocks=2, chunk_size=1)
        proof = json.loads(self.prove([root], [limits]))
        plan = copy.deepcopy(self.plan)
        plan["geometry"] = root["geometry"]
        for slot, encoded_slot in zip(plan["slots"], root["slots"]):
            slot["blocks"] = [
                json.loads((self.path / part["path"]).read_bytes())["blocks"][0]
                for part in encoded_slot["chunks"]
            ]
        expected = native_geometry.validate_plan(plan, limits, pressure_arm._project)
        for actual, projected in zip(proof["roots"][0]["slots"], expected):
            h = hashlib.sha256(
                b"successor-plan-sequence-v1\0"
                + b"".join(bytes.fromhex(value) for value in projected)
            ).hexdigest()
            self.assertEqual(actual["effective_sequence_sha256"], h)
        held, held_limits = self.root(phase="held-out", case="held", base=1000)
        result = json.loads(self.prove([root, held], [limits, held_limits]))
        self.assertEqual(
            [x["coordinate"] for x in result["roots"][1]["slots"]], list(range(18))
        )
        raws = [request.canonical(root), request.canonical(held)]
        keys = [(r["phase"], *r["cell"]) for r in (root, held)]
        with patch.object(
            chunked_plan_proof, "_decode", side_effect=AssertionError("decoded")
        ):
            with self.assertRaisesRegex(ValueError, "pin"):
                chunked_plan_proof.prove(
                    self.fd,
                    raws[::-1],
                    keys,
                    dict(zip(keys, map(digest, raws))),
                    dict(zip(keys, (limits, held_limits))),
                    self.bounds,
                    scratch=self.scratch,
                    project=project_pressure,
                )

    def test_coherent_cross_slot_and_phase_reuse_rejected(self):
        root, limits = self.root()
        early, late = root["slots"][0], root["slots"][1]
        source = json.loads((self.path / early["chunks"][0]["path"]).read_bytes())
        target_path = self.path / late["chunks"][0]["path"]
        target = json.loads(target_path.read_bytes())
        target["blocks"] = source["blocks"]
        raw = request.canonical(target)
        target_path.write_bytes(raw)
        late["chunks"][0]["sha256"] = digest(raw)
        with self.assertRaisesRegex(ValueError, "digest reused"):
            self.prove([root], [limits])
        self.assertFalse(list(self.path.glob("sched-index-*")))

    def test_same_slot_effective_repetition_is_preserved(self):
        root, limits = self.root(blocks=2)
        slot = root["slots"][0]
        first = json.loads((self.path / slot["chunks"][0]["path"]).read_bytes())
        spec = slot["chunks"][1]
        path = self.path / spec["path"]
        second = json.loads(path.read_bytes())
        second["blocks"] = first["blocks"]
        raw = request.canonical(second)
        path.write_bytes(raw)
        spec["sha256"] = digest(raw)
        proof = json.loads(self.prove([root], [limits]))
        self.assertEqual(proof["roots"][0]["slots"][0]["blocks"], 2)

    def test_cross_phase_reuse_and_control_binding(self):
        first, first_limits = self.root()
        second, second_limits = self.root(phase="held-out", case="other", base=1000)
        source = json.loads(
            (self.path / first["slots"][0]["chunks"][0]["path"]).read_bytes()
        )
        spec = second["slots"][0]["chunks"][0]
        path = self.path / spec["path"]
        target = json.loads(path.read_bytes())
        target["blocks"] = source["blocks"]
        raw = request.canonical(target)
        path.write_bytes(raw)
        spec["sha256"] = digest(raw)
        with self.assertRaisesRegex(ValueError, "digest reused"):
            self.prove([first, second], [first_limits, second_limits])
        bad = copy.deepcopy(first)
        bad["controls"]["seal_coordinate"] = 4
        with self.assertRaisesRegex(ValueError, "controls mismatch"):
            self.prove([bad], [first_limits])
        self.assertFalse(list(self.path.glob("sched-index-*")))

    def test_chunk_nofollow_and_explicit_scope(self):
        root, limits = self.root()
        spec = root["slots"][0]["chunks"][0]
        path = self.path / spec["path"]
        chunk = json.loads(path.read_bytes())
        chunk["phase"] = "held-out"
        raw = request.canonical(chunk)
        path.write_bytes(raw)
        spec["sha256"] = digest(raw)
        with self.assertRaisesRegex(ValueError, "identity"):
            self.prove([root], [limits])
        path.unlink()
        path.symlink_to("missing")
        with self.assertRaises((ValueError, OSError)):
            self.prove([root], [limits])
        self.assertFalse(list(self.path.glob("sched-index-*")))

    def test_reorder_pins_bounds_and_late_failure(self):
        root, limits = self.root(blocks=2)
        broken = copy.deepcopy(root)
        broken["slots"][-1]["chunks"].reverse()
        with self.assertRaisesRegex(ValueError, "range"):
            self.prove([broken], [limits])
        for field in ("chunk_bytes", "total_bytes", "max_chunks", "max_records"):
            bounds = dict(self.bounds, **{field: 1})
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.prove([root], [limits], bounds=bounds)
        (self.path / root["slots"][-1]["chunks"][-1]["path"]).write_bytes(b"corrupt")
        with self.assertRaises(ValueError):
            self.prove([root], [limits])
        self.assertFalse(list(self.path.glob("sched-index-*")))

    def test_scratch_exhaustion_cleans_up(self):
        root, limits = self.root(blocks=300, chunk_size=20)
        with self.assertRaisesRegex(ValueError, "scratch"):
            self.prove(
                [root],
                [limits],
                scratch=dict(directory=str(self.path), max_bytes=65536),
            )
        self.assertFalse(list(self.path.glob("sched-index-*")))

    def test_wrong_root_pin_and_projector_failure(self):
        root, limits = self.root()
        raw = request.canonical(root)
        key = (root["phase"], *root["cell"])
        with self.assertRaisesRegex(ValueError, "pin"):
            chunked_plan_proof.prove(
                self.fd,
                [raw],
                [key],
                {key: "0" * 64},
                {key: limits},
                self.bounds,
                scratch=self.scratch,
                project=project_pressure,
            )
        with self.assertRaisesRegex(RuntimeError, "projection"):
            self.prove(
                [root],
                [limits],
                project=lambda *_: (_ for _ in ()).throw(RuntimeError("projection")),
            )
        self.assertFalse(list(self.path.glob("sched-index-*")))

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_DEEP_PLAN_TEST") == "1",
        "set SCHED_FLOW_DEEP_PLAN_TEST=1 for 60k shutdown blocks",
    )
    def test_shutdown_ten_thousand_blocks_per_slot(self):
        root, limits = self.root(blocks=10000, chunk_size=100)
        result = json.loads(self.prove([root], [limits]))
        self.assertEqual(
            [s["blocks"] for s in result["roots"][0]["slots"]], [10000] * 6
        )
        self.assertFalse(list(self.path.glob("sched-index-*")))


if __name__ == "__main__":
    unittest.main()
