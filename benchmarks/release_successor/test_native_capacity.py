import copy
import hashlib
import json
import unittest
from unittest.mock import patch

import native_capacity
import scoring
import test_native_file_cancel_binding
import test_plan_binding
import test_pressure_arm
import test_native_role_resolver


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

    def test_affine_frozen_fixture_and_classes(self):
        frozen = frozen_fixture()
        case = "affine-chase/warm/fits-llc"
        area = test_plan_binding.geometry("affine-chase", "nominal", "warm", "fits-llc")
        classes = sorted(area["populations"])
        frozen.update(
            case=case,
            classes=classes,
            offers_per_class=dict.fromkeys(classes, 1),
            progress_budget_ns=dict.fromkeys(classes, 51000),
        )
        frozen["settings"].update(
            cache="warm", working_set="fits-llc", target_llc_bytes=1048576
        )
        for slot in frozen["primary"]:
            descriptor = slot["arm_descriptor"]
            descriptor["case"] = case
            descriptor["controls"] = frozen["settings"].copy()
            descriptor["geometry"].update(
                fixture="affine-chase",
                cutoff_ns=area["cutoff_ns"],
                cache="warm",
                working_set="fits-llc",
                target_llc_bytes=1048576,
                elements=8192,
            )
            slot["ledger_sha256"] = test_plan_binding.commitment(descriptor)
        test_plan_binding.score.validate_plan(frozen)
        key = ("chase", case, "nominal")
        plan = dict(
            phase="calibration",
            cell=list(key),
            geometry=dict(blocks=1, offers_per_block=dict.fromkeys(classes, 1)),
        )
        with self.assertRaisesRegex(ValueError, "cannot reach floor"):
            native_capacity.validate([plan], **params(frozen, key))
        plan["geometry"]["offers_per_block"] = {"ves": 1}
        with self.assertRaisesRegex(ValueError, "fixture or classes mismatch"):
            native_capacity.validate([plan], **params(frozen, key))
        plan["geometry"]["offers_per_block"] = dict.fromkeys(classes, 1)
        wrong = copy.deepcopy(frozen)
        for slot in wrong["primary"]:
            slot["arm_descriptor"]["geometry"]["fixture"] = "chase"
            slot["ledger_sha256"] = test_plan_binding.commitment(slot["arm_descriptor"])
        with self.assertRaises(ValueError):
            native_capacity.validate([plan], **params(wrong, key))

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


class PressureCapacityTest(unittest.TestCase):
    @staticmethod
    def rule(scope, population, floor):
        return dict(
            scope=scope, population=population, metric="p99", minimum_count=floor
        )

    def test_frozen_pressure_plans_are_pinned_and_classes_checked(self):
        for family in ("memory", "shutdown"):
            with self.subTest(family=family):
                plan = test_pressure_arm.data(family)[0]
                plan["cell"][1] = family
                key = tuple(plan["cell"])
                frozen = frozen_fixture()
                area = test_plan_binding.geometry(family, "nominal", None, None)
                classes = sorted(
                    area["populations"].keys() - {"quiescence", "native-cancel-ack"}
                )
                frozen.update(
                    case=family,
                    classes=classes,
                    offers_per_class=dict.fromkeys(classes, 1),
                    progress_budget_ns=dict.fromkeys(classes, 51000),
                )
                for slot in frozen["primary"]:
                    descriptor = slot["arm_descriptor"]
                    descriptor["case"] = family
                    descriptor["geometry"].update(
                        fixture=family, cutoff_ns=area["cutoff_ns"]
                    )
                    slot["ledger_sha256"] = test_plan_binding.commitment(descriptor)
                test_plan_binding.score.validate_plan(frozen)
                with self.assertRaisesRegex(ValueError, "cannot reach floor"):
                    native_capacity.validate([plan], **params(frozen, key))
                forged = copy.deepcopy(frozen)
                forged["classes"].pop()
                with self.assertRaises(ValueError):
                    native_capacity.validate([plan], **params(forged, key))
                wrong = params(frozen, key)
                wrong["frozen_plan_pins"][key] = "0" * 64
                with self.assertRaisesRegex(ValueError, "pin or bound"):
                    native_capacity.validate([plan], **wrong)

    def test_signed_pressure_rejects_before_indexes(self):
        for family in ("memory", "shutdown"):
            with self.subTest(family=family):
                sample = test_pressure_arm.data(family)
                # Resolver fixture expects captures in position four.
                resolver_data = [
                    sample[0],
                    sample[1],
                    sample[2],
                    None,
                    sample[3],
                    sample[5],
                ]
                fixture = test_native_role_resolver.NativeRoleResolverTest(
                    methodName="runTest"
                )
                with patch(
                    "test_native_evidence.data", return_value=resolver_data
                ), patch("test_native_role_resolver.data", return_value=resolver_data):
                    fixture.setUp()
                self.addCleanup(fixture.doCleanups)
                frozen = frozen_fixture()
                area = test_plan_binding.geometry(family, "nominal", None, None)
                classes = sorted(
                    area["populations"].keys() - {"quiescence", "native-cancel-ack"}
                )
                frozen.update(
                    case="case",
                    classes=classes,
                    offers_per_class=dict.fromkeys(classes, 1),
                    progress_budget_ns=dict.fromkeys(classes, 51000),
                )
                for slot in frozen["primary"]:
                    descriptor = slot["arm_descriptor"]
                    descriptor["case"] = "case"
                    descriptor["geometry"].update(
                        fixture=family, cutoff_ns=area["cutoff_ns"]
                    )
                    slot["ledger_sha256"] = test_plan_binding.commitment(descriptor)
                test_plan_binding.score.validate_plan(frozen)
                seen = []
                read = scoring.read_capture_snapshot

                def observe(fd, path, pin, limit):
                    seen.append(path)
                    return read(fd, path, pin, limit)

                with patch.object(
                    scoring, "read_capture_snapshot", side_effect=observe
                ):
                    with self.assertRaisesRegex(ValueError, "cannot reach floor"):
                        fixture.resolve(
                            fixture.resolver(),
                            capacity_gate=params(frozen, fixture.key),
                        )
                self.assertTrue(seen)
                self.assertFalse(
                    any(
                        path.endswith("-index") or path.endswith("-block")
                        for path in seen
                    )
                )

    def test_memory_uses_frozen_ordinal_and_action(self):
        plan = test_pressure_arm.data("memory")[0]
        expected = {
            "fill/demand": 8,
            "replace/demand": 2,
            "replace/return": 2,
            "release/return": 6,
        }
        self.assertEqual(
            native_capacity._pressure_slot_maxima(plan, plan["slots"][0]), expected
        )
        for population, maximum in expected.items():
            native_capacity._validate_pressure_capacity(
                plan, [self.rule("class", population, maximum)]
            )
            with self.assertRaisesRegex(ValueError, "cannot reach floor"):
                native_capacity._validate_pressure_capacity(
                    plan, [self.rule("class", population, maximum + 1)]
                )
        broken = copy.deepcopy(plan)
        broken["slots"][0]["blocks"][0]["trace"]["offers"].reverse()
        with self.assertRaises(ValueError):
            native_capacity._validate_pressure_capacity(
                broken, [self.rule("class", "fill/demand", 1)]
            )

    def test_shutdown_all_phases_are_possible_and_lifecycle_is_per_block(self):
        plan = test_pressure_arm.data("shutdown")[0]
        expected = dict.fromkeys(("open/work", "overlap/work", "sealed/work"), 24)
        self.assertEqual(
            native_capacity._pressure_slot_maxima(plan, plan["slots"][0]), expected
        )
        for population in expected:
            native_capacity._validate_pressure_capacity(
                plan, [self.rule("class", population, 24)]
            )
            with self.assertRaisesRegex(ValueError, "cannot reach floor"):
                native_capacity._validate_pressure_capacity(
                    plan, [self.rule("class", population, 25)]
                )
        native_capacity._validate_pressure_capacity(
            plan, [self.rule("lifecycle-v1", "@lifecycle", 1)]
        )
        with self.assertRaisesRegex(ValueError, "cannot reach floor"):
            native_capacity._validate_pressure_capacity(
                plan, [self.rule("lifecycle-v1", "@lifecycle", 2)]
            )

    def test_no_pooling_and_bad_block_coverage(self):
        plan = test_pressure_arm.data("memory")[0]
        plan["slots"][-1]["blocks"] = []
        with self.assertRaisesRegex(ValueError, "block coverage"):
            native_capacity._validate_pressure_capacity(
                plan, [self.rule("class", "fill/demand", 1)]
            )
