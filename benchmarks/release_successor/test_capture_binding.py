import copy
import json
import unittest
from unittest import mock

import role_resolution

import capture_binding
import request


class CaptureBindingTest(unittest.TestCase):
    def setUp(self):
        self.scope = dict(
            host_id="host",
            boot_id="boot",
            cgroup_id="group",
            cpus=[1, 2],
            memory_max_bytes=10,
            memory_swap_max_bytes=0,
            scratch_max_bytes=3,
            network="none",
        )
        cell = dict(family="scan", case="case", load="load")
        manifest = request.canonical(dict(cells=[cell]))
        conditions = request.canonical(
            dict(
                format="release-network-conditions-v1",
                lab_conditions_sha256=request.sha(b"lab"),
                cells=[cell | {"network": "none"}],
            )
        )
        reservation = dict(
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
            network="none",
            not_before_ns=1,
            expires_ns=2,
            conditions_sha256=request.sha(conditions),
        )
        raw = request.canonical(reservation)
        pin = request.sha(raw)
        attempts = [
            dict(slot_id="slot", fixed_sha256="1" * 64, candidate_sha256="2" * 64)
        ]
        evidence = dict(
            format="release-evidence-v3",
            **cell,
            phase="calibration",
            manifest_sha256=request.sha(manifest),
            build_receipt_sha256="d" * 64,
            artifact_scope=dict(revision="a" * 40, tree="b" * 40),
            capture_scope=copy.deepcopy(self.scope),
            attempts=attempts
        )
        signed = request.canonical(
            dict(
                phase="calibration",
                reservation_sha256=pin,
                manifest_sha256=request.sha(manifest),
                attempts=[cell | {"slot_id": "slot"}],
            )
        )
        observations = {}
        namespaces = {}
        for arm in ("fixed", "candidate"):
            observations[("slot", arm)] = dict(
                phase="calibration",
                request_sha256=request.sha(signed),
                reservation_sha256=pin,
                **cell,
                slot_id="slot",
                arm=arm,
                capture_sha256=attempts[0][arm + "_sha256"],
                candidate_revision="a" * 40,
                candidate_tree="b" * 40,
                network="none",
                namespace_id=None,
                isolation_verified=True,
                unexpected_access=False,
                loopback_only=False
            )
            namespaces[("slot", arm)] = None
        self.args = dict(
            reservation_bytes=raw,
            reservation_sha256=pin,
            phase_manifest_sha256=request.sha(manifest),
            build_receipt_sha256="d" * 64,
            candidate_revision="a" * 40,
            candidate_tree="b" * 40,
            phase="calibration",
            evidence=evidence,
            trusted_capture_scope=self.scope,
            trusted_boot_id="boot",
            conditions_bytes=conditions,
            lab_conditions_bytes=b"lab",
            expected_lab_conditions_sha256=request.sha(b"lab"),
            manifest_bytes=manifest,
            request_bytes=signed,
            request_sha256=request.sha(signed),
            expected_cell=("scan", "case", "load"),
            trusted_observations=observations,
            trusted_namespaces=namespaces,
        )

    def rebind(self, args, reservation):
        raw = request.canonical(reservation)
        result = copy.deepcopy(args)
        result.update(reservation_bytes=raw, reservation_sha256=request.sha(raw))
        signed = request.parse(result["request_bytes"])
        signed["reservation_sha256"] = request.sha(raw)
        result["request_bytes"] = request.canonical(signed)
        result["request_sha256"] = request.sha(result["request_bytes"])
        for observation in result["trusted_observations"].values():
            observation["reservation_sha256"] = request.sha(raw)
            observation["request_sha256"] = result["request_sha256"]
        return result

    def test_valid_and_snapshot(self):
        result = capture_binding.bind(**self.args)
        result["cpus"].append(3)
        self.assertEqual(self.scope["cpus"], [1, 2])

    def test_pin_and_identity_substitution(self):
        for field, value in (
            ("reservation_sha256", "0" * 64),
            ("phase_manifest_sha256", "0" * 64),
            ("build_receipt_sha256", "0" * 64),
            ("candidate_revision", "0" * 40),
            ("candidate_tree", "0" * 40),
            ("phase", "held-out"),
        ):
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture_binding.bind(**(self.args | {field: value}))
        altered = self.args["reservation_bytes"] + b" "
        with self.assertRaises(ValueError):
            capture_binding.bind(**(self.args | {"reservation_bytes": altered}))

    def test_scope_and_boot_substitution(self):
        for field, value in (
            ("host_id", "other"),
            ("boot_id", "other"),
            ("cgroup_id", "other"),
            ("cpus", [1]),
            ("memory_max_bytes", 11),
            ("memory_swap_max_bytes", 1),
            ("scratch_max_bytes", 4),
            ("network", "private-netns-ipv4-loopback"),
        ):
            scope = self.scope | {field: value}
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture_binding.bind(**(self.args | {"trusted_capture_scope": scope}))
        evidence = copy.deepcopy(self.args["evidence"])
        evidence["capture_scope"]["host_id"] = "other"
        with self.assertRaises(ValueError):
            capture_binding.bind(**(self.args | {"evidence": evidence}))

    def test_boolean_scope_values_are_not_integers(self):
        scope = self.scope | {"cpus": [0], "memory_max_bytes": 1}
        reservation = request.parse(self.args["reservation_bytes"])
        reservation.update(cpus=[0], memory_max_bytes=1)
        raw = json.dumps(reservation).encode()
        evidence = copy.deepcopy(self.args["evidence"])
        evidence["capture_scope"] = copy.deepcopy(scope)
        args = self.rebind(self.args, reservation) | {
            "trusted_capture_scope": scope,
            "evidence": evidence,
        }
        capture_binding.bind(**args)
        for field, value in (("cpus", [False]), ("memory_max_bytes", True)):
            with self.subTest(source="evidence", field=field), self.assertRaises(
                ValueError
            ):
                changed = copy.deepcopy(evidence)
                changed["capture_scope"][field] = value
                capture_binding.bind(**(args | {"evidence": changed}))
            with self.subTest(source="reservation", field=field), self.assertRaises(
                ValueError
            ):
                changed = reservation | {field: value}
                altered = json.dumps(changed).encode()
                capture_binding.bind(**self.rebind(args, changed))

    def test_mixed_phase_network_entitlement(self):
        reservation = request.parse(self.args["reservation_bytes"])
        reservation["network"] = "private-netns-ipv4-loopback"
        capture_binding.bind(**self.rebind(self.args, reservation))

    def test_tcp_namespace_and_loopback(self):
        args = copy.deepcopy(self.args)
        cell = dict(family="ordinary-tcp", case="case", load="load")
        args["expected_cell"] = ("ordinary-tcp", "case", "load")
        args["manifest_bytes"] = request.canonical(dict(cells=[cell]))
        args["phase_manifest_sha256"] = request.sha(args["manifest_bytes"])
        args["conditions_bytes"] = request.canonical(
            dict(
                format="release-network-conditions-v1",
                lab_conditions_sha256=request.sha(b"lab"),
                cells=[cell | {"network": "private-netns-ipv4-loopback"}],
            )
        )
        reservation = request.parse(args["reservation_bytes"])
        reservation.update(
            network="private-netns-ipv4-loopback",
            manifest_sha256=args["phase_manifest_sha256"],
            conditions_sha256=request.sha(args["conditions_bytes"]),
        )
        signed = request.parse(args["request_bytes"])
        signed.update(
            manifest_sha256=args["phase_manifest_sha256"],
            attempts=[cell | {"slot_id": "slot"}],
        )
        args["request_bytes"] = request.canonical(signed)
        args = self.rebind(args, reservation)
        args["evidence"].update(**cell, manifest_sha256=args["phase_manifest_sha256"])
        args["trusted_capture_scope"]["network"] = "private-netns-ipv4-loopback"
        args["evidence"]["capture_scope"]["network"] = "private-netns-ipv4-loopback"
        for key, observation in args["trusted_observations"].items():
            observation.update(
                family="ordinary-tcp",
                network="private-netns-ipv4-loopback",
                namespace_id="ns-1",
                loopback_only=True,
            )
            args["trusted_namespaces"][key] = "ns-1"
        capture_binding.bind(**args)
        args["trusted_namespaces"][("slot", "fixed")] = "wrong"
        with self.assertRaises(ValueError):
            capture_binding.bind(**args)

    def test_signed_custody_composition_and_refusal(self):
        args = self.args
        cell = args["expected_cell"]
        trust = dict(
            reservation_sha256=args["reservation_sha256"],
            phase_manifest_sha256=args["phase_manifest_sha256"],
            build_receipt_sha256=args["build_receipt_sha256"],
            candidate_revision=args["candidate_revision"],
            candidate_tree=args["candidate_tree"],
        )
        trust_bytes = request.canonical(trust)
        descriptor = request.canonical(args["evidence"])
        accepted = (
            args["request_bytes"],
            args["manifest_bytes"],
            b"acceptance",
            b"owner",
            b"custodian",
            b"index",
            (descriptor,),
        )
        snapshots = {
            (*cell, *key): request.canonical(value)
            for key, value in args["trusted_observations"].items()
        }
        content = {
            "reservation": args["reservation_bytes"],
            "reservation-conditions": args["conditions_bytes"],
            "lab-conditions": args["lab_conditions_bytes"],
        }
        resolver = object.__new__(role_resolution.RoleResolver)
        kwargs = dict(
            trust_bytes=trust_bytes,
            expected_trust_sha256="0" * 64,
            expected_mode="synthetic",
            expected_phase="calibration",
            now_ns=5,
            expected_original_request_sha256=args["request_sha256"],
            expected_cells=[cell],
            expected_conditions_sha256=request.sha(args["conditions_bytes"]),
            expected_lab_conditions_sha256=args["expected_lab_conditions_sha256"],
        )

        def verifier(*, observation_bytes, **identity):
            return dict(
                observation=request.parse(observation_bytes),
                capture_scope=copy.deepcopy(self.scope),
                boot_id="boot",
                namespace_id=None,
            )

        with mock.patch.object(
            resolver, "validate_evidence_acceptance", return_value=accepted
        ) as acceptance_check, mock.patch.object(
            resolver, "_resolve_signed_network_observations", return_value=snapshots
        ), mock.patch.object(
            resolver, "read", side_effect=lambda role, pin: content[role]
        ):
            self.assertEqual(
                resolver.verify_network_custody(
                    **kwargs, trusted_custody_verifier=verifier
                ),
                {cell: self.scope},
            )
            for refused in (None, lambda **_: None, lambda **_: {"observation": {}}):
                with self.subTest(refused=refused), self.assertRaises(ValueError):
                    resolver.verify_network_custody(
                        **kwargs, trusted_custody_verifier=refused
                    )

            def wrong(*, observation_bytes, **identity):
                result = verifier(observation_bytes=observation_bytes, **identity)
                result["boot_id"] = "other"
                return result

            with self.assertRaises(ValueError):
                resolver.verify_network_custody(
                    **kwargs, trusted_custody_verifier=wrong
                )

            def substituted(*, observation_bytes, **identity):
                result = verifier(observation_bytes=observation_bytes, **identity)
                result["observation"]["arm"] = "other"
                return result

            with self.assertRaises(ValueError):
                resolver.verify_network_custody(
                    **kwargs, trusted_custody_verifier=substituted
                )
            shared_scope = copy.deepcopy(self.scope)
            count = [0]

            def mutating(*, observation_bytes, **identity):
                count[0] += 1
                if count[0] == 2:
                    shared_scope["host_id"] = "other"
                return dict(
                    observation=request.parse(observation_bytes),
                    capture_scope=shared_scope,
                    boot_id="boot",
                    namespace_id=None,
                )

            with self.assertRaises(ValueError):
                resolver.verify_network_custody(
                    **kwargs, trusted_custody_verifier=mutating
                )
            acceptance_check.reset_mock()
            with mock.patch.object(
                resolver,
                "_verify_network_custody",
                wraps=resolver._verify_network_custody,
            ) as checked:
                with self.assertRaises((ValueError, KeyError)):
                    resolver.replay_accepted_cells(
                        **kwargs,
                        trusted_custody_verifier=verifier,
                        scorer=None,
                        build=None,
                        artifact_scope={},
                        cell_bindings={}
                    )
                checked.assert_called_once()
                acceptance_check.assert_called_once()

    def test_untrusted_or_wrong_observations_rejected(self):
        for field, value in (
            ("family", "other"),
            ("arm", "candidate"),
            ("request_sha256", "0" * 64),
            ("network", "private-netns-ipv4-loopback"),
            ("isolation_verified", False),
            ("unexpected_access", True),
        ):
            args = copy.deepcopy(self.args)
            args["trusted_observations"][("slot", "fixed")][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture_binding.bind(**args)
        args = copy.deepcopy(self.args)
        del args["trusted_observations"][("slot", "candidate")]
        with self.assertRaises(ValueError):
            capture_binding.bind(**args)
        args = self.args | {"conditions_bytes": self.args["conditions_bytes"] + b" "}
        with self.assertRaises(ValueError):
            capture_binding.bind(**args)


if __name__ == "__main__":
    unittest.main()
