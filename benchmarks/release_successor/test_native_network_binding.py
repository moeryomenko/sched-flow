import copy
import json
import unittest
from unittest.mock import Mock, patch

import native_network_binding
import request


def make():
    cells = [("ordinary-tcp", "tcp-case", "nominal"), ("scan", "scan-case", "nominal")]
    plans, plan_bytes, plan_pins, manifest_cells, descriptors = [], [], {}, [], []
    attempt_rows, pins = [], {}
    for cell in cells:
        slots = [
            dict(
                id=f"slot-{i}",
                coordinate=i,
                order="fixed-first" if i % 2 == 0 else "candidate-first",
                blocks=[dict(value=i)],
            )
            for i in range(6)
        ]
        plan = dict(
            version=1,
            phase="calibration",
            cell=list(cell),
            geometry=dict(offers_per_block={"work": 1}),
            slots=slots,
        )
        envelope = dict(
            format="successor-native-score-plan-v2",
            plan=plan,
            classes=["work"],
            objective="diagnostic",
            evidence_format="successor-native-evidence-v1",
        )
        raw = request.canonical(envelope)
        pin = request.sha(raw)
        plans.append(plan)
        plan_bytes.append(raw)
        plan_pins[cell] = pin
        manifest_cells.append(
            dict(
                family=cell[0],
                case=cell[1],
                load=cell[2],
                score_plan_sha256=pin,
                native_contract=dict(
                    format="successor-native-cell-contract-v1",
                    plan=plan,
                    classes=["work"],
                    objective="diagnostic",
                    evidence_format="successor-native-evidence-v1",
                ),
            )
        )
        attempts = []
        for slot in slots:
            h = request.sha(request.canonical(slot))
            arm_pins = {
                arm: request.sha(request.canonical([*cell, slot["id"], arm]))
                for arm in ("fixed", "candidate")
            }
            attempts.append(
                dict(
                    slot_id=slot["id"],
                    order=slot["order"],
                    descriptor_sha256=h,
                    fixed_index_sha256=arm_pins["fixed"],
                    candidate_index_sha256=arm_pins["candidate"],
                )
            )
            attempt_rows.append(
                dict(
                    family=cell[0],
                    case=cell[1],
                    load=cell[2],
                    slot_id=slot["id"],
                    order=slot["order"],
                    descriptor_sha256=h,
                    arms=(
                        ["fixed", "candidate"]
                        if slot["order"] == "fixed-first"
                        else ["candidate", "fixed"]
                    ),
                )
            )
            for arm, value in arm_pins.items():
                pins[("calibration", *cell, slot["id"], arm)] = value
        descriptors.append(
            dict(
                format="successor-native-evidence-v1",
                phase="calibration",
                cell=list(cell),
                score_plan_sha256=pin,
                attempts=attempts,
            )
        )
    manifest = request.canonical(dict(cells=manifest_cells))
    lab = b"lab"
    conditions = request.canonical(
        dict(
            format="release-network-conditions-v1",
            lab_conditions_sha256=request.sha(lab),
            cells=[
                dict(
                    family=c[0],
                    case=c[1],
                    load=c[2],
                    network=(
                        "private-netns-ipv4-loopback"
                        if c[0] == "ordinary-tcp"
                        else "none"
                    ),
                )
                for c in cells
            ],
        )
    )
    reservation = request.canonical(
        dict(
            format="release-reservation-v3",
            id="reservation",
            candidate_revision="a" * 40,
            candidate_tree="b" * 40,
            manifest_sha256=request.sha(manifest),
            host_id="host",
            cgroup_id="group",
            cpus=[1, 2],
            memory_max_bytes=10,
            memory_swap_max_bytes=0,
            scratch_max_bytes=3,
            network="private-netns-ipv4-loopback",
            not_before_ns=1,
            expires_ns=2,
            conditions_sha256=request.sha(conditions),
        )
    )
    original = request.canonical(
        dict(
            phase="calibration",
            reservation_sha256=request.sha(reservation),
            manifest_sha256=request.sha(manifest),
            attempts=attempt_rows,
        )
    )
    for d in descriptors:
        d["manifest_sha256"] = request.sha(manifest)
    observations = {}
    for (phase, *rest), pin in pins.items():
        family, case, load, slot, arm = rest
        tcp = family == "ordinary-tcp"
        obs = dict(
            format="successor-synthetic-native-network-observation-v1",
            phase=phase,
            request_sha256=request.sha(original),
            reservation_sha256=request.sha(reservation),
            family=family,
            case=case,
            load=load,
            slot_id=slot,
            arm=arm,
            arm_index_sha256=pin,
            candidate_revision="a" * 40,
            candidate_tree="b" * 40,
            network="private-netns-ipv4-loopback" if tcp else "none",
            namespace_id="ns-1" if tcp else None,
            isolation_verified=True,
            unexpected_access=False,
            loopback_only=tcp,
        )
        observations[tuple(rest)] = request.canonical(obs)

    def verifier(*, observation_bytes, **_):
        obs = request.parse(observation_bytes)
        return dict(
            observation=obs,
            capture_scope=dict(
                host_id="host",
                boot_id="boot",
                cgroup_id="group",
                cpus=[1, 2],
                memory_max_bytes=10,
                memory_swap_max_bytes=0,
                scratch_max_bytes=3,
                network=obs["network"],
            ),
            boot_id="boot",
            namespace_id=obs["namespace_id"],
        )

    return dict(
        mode="synthetic",
        phase="calibration",
        cells=cells,
        native_binding=dict(
            format="successor-native-evidence-binding-v1",
            plans=plans,
            arm_index_pins=pins,
        ),
        plan_bytes=plan_bytes,
        plan_pins=plan_pins,
        descriptor_bytes=[request.canonical(d) for d in descriptors],
        reservation_bytes=reservation,
        reservation_pin=request.sha(reservation),
        manifest_bytes=manifest,
        manifest_pin=request.sha(manifest),
        request_bytes=original,
        request_pin=request.sha(original),
        conditions_bytes=conditions,
        conditions_pin=request.sha(conditions),
        lab_conditions_bytes=lab,
        lab_conditions_pin=request.sha(lab),
        candidate_revision="a" * 40,
        candidate_tree="b" * 40,
        observations=observations,
        observation_pins={k: request.sha(v) for k, v in observations.items()},
        bounds=dict(
            max_snapshot_bytes=1000000, max_total_bytes=10000000, max_records=100
        ),
        trusted_verifier=verifier,
    )


class NativeNetworkBindingTest(unittest.TestCase):
    def test_mixed_cells_and_order(self):
        args = make()
        result = json.loads(native_network_binding.validate(**args))
        self.assertEqual(len(result["entries"]), 24)
        self.assertEqual(
            [x["arm"] for x in result["entries"][:4]],
            ["fixed", "candidate", "candidate", "fixed"],
        )
        self.assertEqual(result["entries"][0]["cell"], list(args["cells"][0]))
        self.assertEqual(result["entries"][-1]["cell"], list(args["cells"][1]))

    def test_observation_mutations_and_verifier_refusal(self):
        for field, value in (
            ("arm_index_sha256", "0" * 64),
            ("arm", "other"),
            ("family", "scan"),
            ("network", "none"),
            ("namespace_id", "wrong"),
            ("loopback_only", False),
            ("unexpected_access", True),
            ("format", "release-network-observation-v1"),
        ):
            args = make()
            key = next(iter(args["observations"]))
            obs = request.parse(args["observations"][key])
            obs[field] = value
            raw = request.canonical(obs)
            args["observations"][key] = raw
            args["observation_pins"][key] = request.sha(raw)
            if field == "namespace_id":
                original = args["trusted_verifier"]

                def verifier(**kw):
                    result = original(**kw)
                    result["namespace_id"] = "expected"
                    return result

                args["trusted_verifier"] = verifier
            with self.subTest(field=field), self.assertRaises(ValueError):
                native_network_binding.validate(**args)
        args = make()
        args["trusted_verifier"] = lambda **_: None
        with self.assertRaises(ValueError):
            native_network_binding.validate(**args)

    def test_coverage_pins_and_no_verifier_before_preflight(self):
        for change in (
            lambda a: a["observations"].pop(next(iter(a["observations"]))),
            lambda a: a["observation_pins"].update(
                {next(iter(a["observations"])): "0" * 64}
            ),
            lambda a: a["native_binding"]["arm_index_pins"].pop(
                next(iter(a["native_binding"]["arm_index_pins"]))
            ),
            lambda a: a.update(mode="real"),
            lambda a: a.update(conditions_pin="0" * 64),
        ):
            args = make()
            verifier = Mock(side_effect=args["trusted_verifier"])
            args["trusted_verifier"] = verifier
            change(args)
            with self.assertRaises(ValueError):
                native_network_binding.validate(**args)
            verifier.assert_not_called()

    def test_original_arm_reorder_is_rejected_before_verifier(self):
        args = make()
        original = request.parse(args["request_bytes"])
        original["attempts"][0]["arms"].reverse()
        args["request_bytes"] = request.canonical(original)
        args["request_pin"] = request.sha(args["request_bytes"])
        verifier = Mock(side_effect=args["trusted_verifier"])
        args["trusted_verifier"] = verifier
        with self.assertRaisesRegex(ValueError, "arm order"):
            native_network_binding.validate(**args)
        verifier.assert_not_called()

    def test_boolean_plan_substitution_does_not_alias_integer(self):
        args = make()
        args["native_binding"]["plans"][0]["slots"][1]["coordinate"] = True
        with self.assertRaisesRegex(ValueError, "strict native descriptor"):
            native_network_binding.validate(**args)

    def test_late_bad_observation_precedes_every_verifier(self):
        args = make()
        key = list(args["observations"])[-1]
        obs = request.parse(args["observations"][key])
        obs["arm_index_sha256"] = "0" * 64
        raw = request.canonical(obs)
        args["observations"][key] = raw
        args["observation_pins"][key] = request.sha(raw)
        verifier = Mock(side_effect=args["trusted_verifier"])
        args["trusted_verifier"] = verifier
        with self.assertRaises(ValueError):
            native_network_binding.validate(**args)
        verifier.assert_not_called()

    def test_bounds_checked_before_json_and_callback(self):
        for field in ("max_snapshot_bytes", "max_total_bytes", "max_records"):
            args = make()
            args["bounds"][field] = 1
            verifier = Mock(side_effect=args["trusted_verifier"])
            args["trusted_verifier"] = verifier
            with patch.object(request, "parse", side_effect=AssertionError("parsed")):
                with self.assertRaises(ValueError):
                    native_network_binding.validate(**args)
            verifier.assert_not_called()

    def test_verifier_cannot_mutate_later_snapshots_or_proof_pins(self):
        args = make()
        original = args["trusted_verifier"]
        key = list(args["observations"])[-1]
        expected = args["observation_pins"][key]

        def mutating(**kw):
            args["observations"][key] = b"{}"
            args["observation_pins"][key] = "0" * 64
            args["native_binding"]["arm_index_pins"].clear()
            return original(**kw)

        args["trusted_verifier"] = mutating
        proof = json.loads(native_network_binding.validate(**args))
        item = next(
            x
            for x in proof["entries"]
            if tuple(x["cell"]) == key[:3]
            and x["slot_id"] == key[3]
            and x["arm"] == key[4]
        )
        self.assertEqual(item["observation_sha256"], expected)

    def test_wrong_scope_and_cross_cell_reuse(self):
        args = make()
        old = args["trusted_verifier"]

        def wrong(**kw):
            result = old(**kw)
            result["capture_scope"]["host_id"] = "other"
            return result

        args["trusted_verifier"] = wrong
        with self.assertRaisesRegex(ValueError, "reservation"):
            native_network_binding.validate(**args)
        args = make()
        keys = list(args["observations"])
        args["observations"][keys[-1]] = args["observations"][keys[0]]
        args["observation_pins"][keys[-1]] = request.sha(args["observations"][keys[-1]])
        with self.assertRaises(ValueError):
            native_network_binding.validate(**args)


if __name__ == "__main__":
    unittest.main()
