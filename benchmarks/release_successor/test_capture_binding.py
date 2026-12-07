import copy
import json
import unittest

import capture_binding
import request


class CaptureBindingTest(unittest.TestCase):
    def setUp(self):
        self.scope = dict(host_id="host", boot_id="boot", cgroup_id="group", cpus=[1, 2], memory_max_bytes=10, memory_swap_max_bytes=0, scratch_max_bytes=3, network="none")
        reservation = dict(format="release-reservation-v3", id="reservation", candidate_revision="a" * 40, candidate_tree="b" * 40, manifest_sha256="c" * 64, host_id="host", cgroup_id="group", cpus=[1, 2], memory_max_bytes=10, memory_swap_max_bytes=0, scratch_max_bytes=3, network="none", not_before_ns=1, expires_ns=2, conditions_sha256="e" * 64)
        raw = json.dumps(reservation).encode()
        evidence = dict(format="release-evidence-v3", family="scan", phase="calibration", manifest_sha256="c" * 64, build_receipt_sha256="d" * 64, artifact_scope=dict(revision="a" * 40, tree="b" * 40), capture_scope=copy.deepcopy(self.scope))
        self.args = dict(reservation_bytes=raw, reservation_sha256=request.sha(raw), phase_manifest_sha256="c" * 64, build_receipt_sha256="d" * 64, candidate_revision="a" * 40, candidate_tree="b" * 40, phase="calibration", evidence=evidence, trusted_capture_scope=self.scope, trusted_boot_id="boot")

    def test_valid_and_snapshot(self):
        result = capture_binding.bind(**self.args)
        result["cpus"].append(3)
        self.assertEqual(self.scope["cpus"], [1, 2])

    def test_pin_and_identity_substitution(self):
        for field, value in (("reservation_sha256", "0" * 64), ("phase_manifest_sha256", "0" * 64), ("build_receipt_sha256", "0" * 64), ("candidate_revision", "0" * 40), ("candidate_tree", "0" * 40), ("phase", "held-out")):
            with self.subTest(field=field), self.assertRaises(ValueError):
                capture_binding.bind(**(self.args | {field: value}))
        altered = self.args["reservation_bytes"] + b" "
        with self.assertRaises(ValueError):
            capture_binding.bind(**(self.args | {"reservation_bytes": altered}))

    def test_scope_and_boot_substitution(self):
        for field, value in (("host_id", "other"), ("boot_id", "other"), ("cgroup_id", "other"), ("cpus", [1]), ("memory_max_bytes", 11), ("memory_swap_max_bytes", 1), ("scratch_max_bytes", 4), ("network", "private-netns-ipv4-loopback")):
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
        args = self.args | {"reservation_bytes": raw, "reservation_sha256": request.sha(raw), "trusted_capture_scope": scope, "evidence": evidence}
        capture_binding.bind(**args)
        for field, value in (("cpus", [False]), ("memory_max_bytes", True)):
            with self.subTest(source="evidence", field=field), self.assertRaises(ValueError):
                changed = copy.deepcopy(evidence)
                changed["capture_scope"][field] = value
                capture_binding.bind(**(args | {"evidence": changed}))
            with self.subTest(source="reservation", field=field), self.assertRaises(ValueError):
                changed = reservation | {field: value}
                altered = json.dumps(changed).encode()
                capture_binding.bind(**(args | {"reservation_bytes": altered, "reservation_sha256": request.sha(altered)}))

    def test_mixed_phase_network_conflict_fails_closed(self):
        reservation = request.parse(self.args["reservation_bytes"])
        reservation["network"] = "private-netns-ipv4-loopback"
        raw = json.dumps(reservation).encode()
        with self.assertRaises(ValueError):
            capture_binding.bind(**(self.args | {"reservation_bytes": raw, "reservation_sha256": request.sha(raw)}))

    def test_tcp_exact_network(self):
        reservation = request.parse(self.args["reservation_bytes"])
        reservation["network"] = "private-netns-ipv4-loopback"
        raw = json.dumps(reservation).encode()
        scope = self.scope | {"network": reservation["network"]}
        evidence = self.args["evidence"] | {"family": "ordinary-tcp", "capture_scope": scope}
        capture_binding.bind(**(self.args | {"reservation_bytes": raw, "reservation_sha256": request.sha(raw), "trusted_capture_scope": scope, "evidence": evidence}))


if __name__ == "__main__":
    unittest.main()
