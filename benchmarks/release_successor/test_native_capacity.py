import copy
import hashlib
import json
import unittest
from unittest.mock import patch

import native_capacity
import scoring
import test_native_file_cancel_binding
import test_plan_binding


def frozen_fixture():
    frozen, _, _ = test_plan_binding.native_plan("calibration")
    frozen["case"] = "file-pipeline"
    for slot in frozen["primary"]:
        slot["arm_descriptor"]["case"] = frozen["case"]
        slot["ledger_sha256"] = test_plan_binding.commitment(slot["arm_descriptor"])
    test_plan_binding.score.validate_plan(frozen)
    return frozen


def params(frozen, key):
    raw = json.dumps(frozen).encode()
    return dict(
        scorer=test_plan_binding.score,
        frozen_plan_bytes={key: raw},
        frozen_plan_pins={key: hashlib.sha256(raw).hexdigest()},
        max_plan_bytes=1000000,
        max_total_plan_bytes=1000000,
    )


class NativeCapacityTest(unittest.TestCase):
    def setUp(self):
        self.key = ("file", "file-pipeline", "nominal")
        self.frozen = frozen_fixture()
        self.plan = dict(
            phase="calibration",
            cell=list(self.key),
            geometry=dict(blocks=156250, offers_per_block={"file": 64}),
        )

    def test_exact_frozen_plan_and_optimistic_capacity(self):
        result = native_capacity.validate([self.plan], **params(self.frozen, self.key))
        self.assertEqual(result["format"], "successor-native-capacity-necessary-v1")
        self.assertEqual(result["cells"][0]["cell"], list(self.key))
        insufficient = copy.deepcopy(self.plan)
        insufficient["geometry"]["blocks"] -= 1
        with self.assertRaisesRegex(ValueError, "cannot reach floor"):
            native_capacity.validate([insufficient], **params(self.frozen, self.key))

    def test_rejects_bad_pin_scope_fixture_class_and_limits(self):
        args = params(self.frozen, self.key)
        for change in (
            lambda x: x["frozen_plan_pins"].update({self.key: "0" * 64}),
            lambda x: x.update(frozen_plan_bytes={}),
            lambda x: x.update(max_plan_bytes=1),
            lambda x: x.update(max_total_plan_bytes=1),
            lambda x: x.update(max_total_plan_bytes=1 << 40),
        ):
            invalid = {
                k: (v if k == "scorer" else copy.deepcopy(v)) for k, v in args.items()
            }
            change(invalid)
            with self.subTest(change=change), self.assertRaises(ValueError):
                native_capacity.validate([self.plan], **invalid)
        for change in (
            lambda p: p.update(cell=["file", "different", "nominal"]),
            lambda p: p.update(cell=["ordinary-tcp", "file-pipeline", "nominal"]),
            lambda p: p["geometry"].update(offers_per_block={"other": 64}),
            lambda p: p.update(cell=["memory", "file-pipeline", "nominal"]),
        ):
            invalid = copy.deepcopy(self.plan)
            change(invalid)
            new_key = tuple(invalid["cell"])
            with self.subTest(change=change), self.assertRaises(ValueError):
                native_capacity.validate([invalid], **params(self.frozen, new_key))

    def test_frozen_plan_phase_must_match_native_phase(self):
        plan = copy.deepcopy(self.plan)
        plan["phase"] = "held-out"
        with self.assertRaisesRegex(ValueError, "phase mismatch"):
            native_capacity.validate([plan], **params(self.frozen, self.key))

    def test_registry_is_derived_not_supplied(self):
        with self.assertRaises(TypeError):
            native_capacity.validate(
                [self.plan], **params(self.frozen, self.key), requirements=[]
            )

    def test_signed_resolver_rejects_before_indexes_and_default_unchanged(self):
        f = test_native_file_cancel_binding.SignedFileCancelTest(methodName="runTest")
        f.setUp()
        self.addCleanup(f.doCleanups)
        signed, sample = f.make_family("file")
        f.materialize(signed, sample)
        default = f.resolve(signed, sample)
        self.assertEqual(default["format"], "successor-native-block-snapshots-v1")
        events = []
        read = scoring.read_capture_snapshot

        def observe(fd, path, pin, limit):
            events.append(path)
            return read(fd, path, pin, limit)

        gate = params(self.frozen, self.key)
        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaisesRegex(ValueError, "cannot reach floor"):
                f.resolve(signed, sample, capacity_gate=gate)
        self.assertTrue(events)
        self.assertFalse(
            any(path.endswith("-index") or path.endswith("-block") for path in events)
        )

    def test_signed_resolver_rejects_malformed_gate_before_indexes(self):
        f = test_native_file_cancel_binding.SignedFileCancelTest(methodName="runTest")
        f.setUp()
        self.addCleanup(f.doCleanups)
        signed, sample = f.make_family("file")
        f.materialize(signed, sample)
        events = []
        read = scoring.read_capture_snapshot

        def observe(fd, path, pin, limit):
            events.append(path)
            return read(fd, path, pin, limit)

        with patch.object(scoring, "read_capture_snapshot", side_effect=observe):
            with self.assertRaisesRegex(ValueError, "invalid capacity gate"):
                f.resolve(signed, sample, capacity_gate={})
        self.assertFalse(
            any(path.endswith("-index") or path.endswith("-block") for path in events)
        )
