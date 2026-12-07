"""Verify the development CLI audits observed policies, including negative receipts."""

from copy import deepcopy
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest

from test_sample_correction import ROOT, command

sys.path.insert(0, str(ROOT))
from native_policy import shutdown_chronology


CASES = (
    ("scan", "fixed", "observe", "admission", "SCHED_FLOW_SCAN_BINARY"),
    ("file", "fixed", "wait-for-offer", "mailbox", "SCHED_FLOW_IO_BINARY"),
    (
        "cancel",
        "cancel",
        "retirement-first",
        "retirement_order",
        "SCHED_FLOW_PRESSURE_BINARY",
    ),
    ("memory", "memory", "keep-pages", "page_release", "SCHED_FLOW_PRESSURE_BINARY"),
    (
        "shutdown",
        "shutdown",
        "poll-quiescence",
        "quiescence_wait",
        "SCHED_FLOW_PRESSURE_BINARY",
    ),
)


class ContrastTests(unittest.TestCase):
    def test_shutdown_checkpoint_respects_offer_lifecycle(self):
        seal = {
            "sample_ns": 10_000_010,
            "requested": True,
            "execution_quiescent": False,
            "root_publications_pending": False,
            "managed_slot_occupied": True,
            "callback_retirement_pending": False,
            "cpu_work_pending": False,
            "active_flows": 1,
            "validating": 1,
            "device_operations": 0,
            "device_bytes": 0,
            "io_obligation_code": 1,
            "unfinished_runtime_offer": 1,
            "unfinished_age_ns": 10_000_000,
        }
        raw = {
            "seal_start_ns": 10_000_000,
            "seal_return_ns": 10_000_005,
            "callback_release_ns": 16_000_000,
            "quiescent_ns": 17_000_000,
            "joined_ns": 20_000_000,
            "reclaimed_ns": 21_000_000,
            "held_callback_entered_ns": 100,
            "held_callback_returned_ns": 16_000_010,
            "at_seal": seal,
            "timeout": dict(
                seal, sample_ns=15_000_005, validating=0, unfinished_age_ns=15_000_010
            ),
            "observation_deadline_ns": 15_000_005,
            "timed_out": True,
            "pre_seal_accepted": 1,
            "pre_seal_rejected": 0,
            "post_seal_rejected": 0,
            "seal_boundary_offers": 1,
            "events": [
                {
                    "status": "accepted",
                    "runtime_offer": 1,
                    "submit_ns": 10,
                    "accept_ns": 50,
                    "decision_ns": 150,
                    "seal_phase": "pre",
                    "flow_retired_ns": 16_000_020,
                    "receiver_delivery_ns": 16_000_030,
                    "finish_ns": 16_000_040,
                },
                {
                    "status": "rejected",
                    "runtime_offer": 2,
                    "submit_ns": 9_999_900,
                    "decision_ns": 10_000_020,
                    "seal_phase": "overlap",
                    "reject_ns": 10_000_015,
                    "rejection_code": 0,
                },
            ],
        }
        trace = {"seal_ns": 10_000_000, "timeout_control": True}
        shutdown_chronology(trace, raw)
        for field, value, error in (
            ("cpu_work_pending", True, "without a live owner"),
            ("device_bytes", 1, "without a live owner"),
            ("callback_retirement_pending", True, "without a live owner"),
            ("root_publications_pending", True, "in-flight submission"),
        ):
            with self.subTest(field=field):
                changed = deepcopy(raw)
                changed["at_seal"][field] = value
                with self.assertRaisesRegex(ValueError, error):
                    shutdown_chronology(trace, changed)

        for checkpoint in ("at_seal", "timeout"):
            with self.subTest(checkpoint=checkpoint):
                changed = deepcopy(raw)
                changed[checkpoint]["active_flows"] = 0
                with self.assertRaisesRegex(ValueError, "lost the held active flow"):
                    shutdown_chronology(trace, changed)

        # The seal read can occur much later than its sample timestamp, but
        # it still precedes the timeout read for this same unfinished offer.
        changed = deepcopy(raw)
        changed["at_seal"]["unfinished_age_ns"] = 15_000_011
        with self.assertRaisesRegex(ValueError, "unfinished offer age"):
            shutdown_chronology(trace, changed)

        # A non-held receiver can own the slot after its recorded finish.
        # An age extending past quiescence cannot belong to that receiver.
        changed = deepcopy(raw)
        changed.update(
            timed_out=False,
            timeout=None,
            held_callback_entered_ns=None,
            held_callback_returned_ns=None,
            quiescent_ns=11_000_000,
        )
        changed["events"][0:2] = [
            dict(
                changed["events"][0], status="rejected", rejection_code=1, reject_ns=140
            ),
            dict(
                changed["events"][1],
                status="accepted",
                accept_ns=10_000_001,
                flow_retired_ns=10_000_002,
                receiver_delivery_ns=10_000_003,
                finish_ns=10_000_004,
            ),
        ]
        for key in (
            "accept_ns",
            "flow_retired_ns",
            "receiver_delivery_ns",
            "finish_ns",
        ):
            del changed["events"][0][key]
        for key in ("reject_ns", "rejection_code"):
            del changed["events"][1][key]
        changed.update(pre_seal_accepted=0, pre_seal_rejected=1)
        changed["at_seal"].update(
            active_flows=0,
            validating=0,
            io_obligation_code=0,
            unfinished_runtime_offer=2,
            unfinished_age_ns=110,
        )
        trace["timeout_control"] = False
        shutdown_chronology(trace, changed)
        changed["at_seal"]["unfinished_age_ns"] = 1_000_101
        with self.assertRaisesRegex(ValueError, "no matching unfinished offer"):
            shutdown_chronology(trace, changed)

    def test_adapter_failure_and_unavailable_capability_are_distinct(self):
        cpu = min(os.sched_getaffinity(0))
        with tempfile.TemporaryDirectory() as output:
            binary = Path(output) / "pressure"
            for detail, expected in (
                ("an accepted callback never retired", "invalid-block"),
                (
                    "could not start runtime: cause=7 field=0 native_status=38 provider_stage=0",
                    "unsupported",
                ),
            ):
                with self.subTest(expected=expected):
                    binary.write_text(
                        f"#!/usr/bin/env python3\nimport sys\n"
                        f"print({detail!r}, file=sys.stderr)\nraise SystemExit(2)\n"
                    )
                    binary.chmod(0o700)
                    result = command(
                        "native_blocks.py",
                        "development",
                        "cancel",
                        "nominal",
                        binary,
                        "--master",
                        43,
                        "--pair",
                        0,
                        "--blocks",
                        1,
                        "--arm",
                        "fixed",
                        "--deadline-ns",
                        15_000_000,
                        "--cpu",
                        cpu,
                        "--mode",
                        "cancel",
                    )
                    self.assertEqual(result.returncode, 1, result.stderr)
                    receipt = json.loads(result.stdout)
                    self.assertEqual(receipt["status"], expected)
                    self.assertEqual(receipt["rows"], [])
                    self.assertIn(detail, receipt["reason"])

    def test_native_contrasts_and_negative_receipts(self):
        cpu = min(os.sched_getaffinity(0))
        for fixture, fixed, candidate, dimension, binary_var in CASES:
            with self.subTest(fixture=fixture), tempfile.TemporaryDirectory() as output:
                binary = os.environ.get(binary_var)
                if not binary:
                    self.skipTest(f"set {binary_var} to the installed consumer")
                paths = [
                    Path(output) / f"{arm}.ndjson" for arm in ("fixed", "candidate")
                ]
                common = ("--master", 43, "--pair", 0, "--blocks", 1)
                scan = (
                    ("--cache", "warm", "--working-set", "fits-llc")
                    if fixture == "scan"
                    else ()
                )
                scale = (
                    ("--elements", 8192, "--count", 8)
                    if fixture == "scan"
                    else ("--count", 8) if fixture == "file" else ()
                )

                def develop(path, arm, mode):
                    result = command(
                        "native_blocks.py",
                        "development",
                        fixture,
                        "nominal",
                        binary,
                        *common,
                        *scan,
                        *scale,
                        "--deadline-ns",
                        15_000_000,
                        "--cpu",
                        cpu,
                        "--mode",
                        mode,
                        "--arm",
                        arm,
                    )
                    self.assertEqual(
                        result.returncode, 0, result.stderr or result.stdout
                    )
                    path.write_text(result.stdout)
                    return json.loads(result.stdout)

                def audit():
                    return command(
                        "native_blocks.py",
                        "audit",
                        fixture,
                        "nominal",
                        *paths,
                        *common,
                        *scan,
                    )

                left = develop(paths[0], "fixed", fixed)
                right = develop(paths[1], "candidate", candidate)
                self.assertEqual(left["ledger_sha256"], right["ledger_sha256"])
                self.assertEqual(
                    left["resources"]["resource_limits"],
                    right["resources"]["resource_limits"],
                )
                result = audit()
                self.assertEqual(result.returncode, 0, result.stderr)
                report = json.loads(result.stdout)
                self.assertEqual(report["contrast"], dimension)
                self.assertEqual(report["status"], "inconclusive")  # one short block

                if fixture == "scan":
                    changed = json.loads(json.dumps(right))
                    llc = changed["raw"]["llc"]
                    llc["bytes"] *= 2
                    changed["resources"]["resource_limits"]["llc"] = llc
                    paths[1].write_text(json.dumps(changed) + "\n")
                    result = audit()
                    self.assertEqual(result.returncode, 2)
                    self.assertIn(
                        "changed unrelated native resource limits", result.stderr
                    )

                if fixture == "shutdown":
                    for problem in ("arena", "finish", "rejection", "obligation"):
                        with self.subTest(shutdown=problem):
                            changed = json.loads(json.dumps(right))
                            raw, resources = changed["raw"], changed["resources"]
                            if problem == "arena":
                                raw["reclamation"]["bytes_after_join"] *= 2
                                extent = raw["reclamation"]["bytes_after_join"]
                                raw["at_seal"]["retained_bytes"] = extent
                                resources["retained_peak_exact_bytes"] = extent
                                resources["resource_limits"][
                                    "held_arena_bytes"
                                ] = extent
                            elif problem == "finish":
                                event = next(
                                    e
                                    for e in raw["events"]
                                    if e["status"] == "accepted"
                                )
                                event["finish_ns"] = raw["quiescent_ns"] + 1
                                changed["rows"][event["id"]]["terminal"] = event[
                                    "finish_ns"
                                ]
                            elif problem == "rejection":
                                event = next(
                                    e
                                    for e in raw["events"]
                                    if e.get("seal_phase") == "post"
                                )
                                event["rejection_code"] = 10
                            else:
                                raw["at_seal"]["execution_quiescent"] = True
                            paths[1].write_text(json.dumps(changed) + "\n")
                            self.assertEqual(audit().returncode, 2)

                    changed = json.loads(json.dumps(right))
                    raw = changed["raw"]
                    seal = raw["seal_start_ns"]
                    overlap = next(
                        event
                        for event in reversed(raw["events"])
                        if event["status"] == "rejected" and event["submit_ns"] < seal
                    )
                    row = changed["rows"][overlap["id"]]
                    if overlap["seal_phase"] == "pre":
                        raw["pre_seal_rejected"] -= 1
                        raw["seal_boundary_offers"] += 1
                        row["population"] = "overlap/work"
                    overlap.update(
                        seal_phase="overlap",
                        decision_ns=seal,
                        rejection_code=0,
                        reject_ns=seal,
                    )
                    row["terminal"] = seal
                    paths[1].write_text(json.dumps(changed) + "\n")
                    self.assertEqual(audit().returncode, 0)
                    overlap["reject_ns"] -= 1
                    row["terminal"] -= 1
                    paths[1].write_text(json.dumps(changed) + "\n")
                    result = audit()
                    self.assertEqual(result.returncode, 2)
                    self.assertIn(
                        "invalid shutdown overlap-seal rejection", result.stderr
                    )

                for field in ("policy", "requested", "resources", "limits", "binary"):
                    with self.subTest(tamper=field):
                        changed = json.loads(json.dumps(right))
                        if field == "policy":
                            del changed["raw"]["policy"]
                        elif field == "requested":
                            changed["requested"]["mode"] = fixed
                        elif field == "resources":
                            changed["resources"]["resource_limits"]["cpu"] += 1
                        elif field == "limits":
                            key = (
                                "mapping_cap_bytes"
                                if fixture == "memory"
                                else "runtime_backing_bytes"
                            )
                            limit = "mapping_bytes" if fixture == "memory" else key
                            changed["raw"][key] += 4096
                            changed["resources"]["resource_limits"][limit] += 4096
                        else:
                            changed["binary_sha256"] = "0" * 64
                        paths[1].write_text(json.dumps(changed) + "\n")
                        self.assertNotEqual(audit().returncode, 0)

                develop(paths[1], "candidate", "repeat" if fixture == "file" else fixed)
                result = audit()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIsNone(json.loads(result.stdout)["contrast"])

                if fixture == "file":
                    changed = left
                    changed["raw"]["backend"] = "simulated-file"
                    changed["resources"]["resource_limits"][
                        "backend"
                    ] = "simulated-file"
                    changed["effective"]["backend"] = "simulated-file"
                    paths[0].write_text(json.dumps(changed) + "\n")
                    result = audit()
                    self.assertEqual(result.returncode, 2)
                    self.assertIn("unexpected FILE backend", result.stderr)

    def test_historical_shutdown_validates_outcomes_without_policy_evidence(self):
        cpu = min(os.sched_getaffinity(0))
        binary = os.environ.get("SCHED_FLOW_PRESSURE_BINARY")
        if not binary:
            self.skipTest("set SCHED_FLOW_PRESSURE_BINARY to the installed consumer")
        common = ("--master", 43, "--pair", 0, "--blocks", 1)
        with tempfile.TemporaryDirectory() as output:
            fixed, candidate = [
                Path(output) / f"{arm}.ndjson" for arm in ("fixed", "candidate")
            ]
            for path, arm in ((fixed, "fixed"), (candidate, "candidate")):
                result = command(
                    "native_blocks.py",
                    "development",
                    "shutdown",
                    "nominal",
                    binary,
                    *common,
                    "--deadline-ns",
                    15_000_000,
                    "--cpu",
                    cpu,
                    "--mode",
                    "shutdown",
                    "--arm",
                    arm,
                )
                self.assertEqual(result.returncode, 0, result.stderr or result.stdout)
                receipt = json.loads(result.stdout)
                for key in (
                    "policy",
                    "runtime_threads",
                    "runtime_backing_bytes",
                    "caller_affinity",
                ):
                    del receipt["raw"][key]
                for key in ("policy_evidence_version", "caller_affinity"):
                    del receipt["control"][key]
                del receipt["effective"]["quiescence_wait"]
                del receipt["resources"]["resource_limits"]
                path.write_text(json.dumps(receipt) + "\n")

            def audit():
                return command(
                    "native_blocks.py",
                    "audit",
                    "shutdown",
                    "nominal",
                    fixed,
                    candidate,
                    *common,
                )

            result = audit()
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout)
            self.assertIsNone(report["contrast"])
            self.assertEqual(report["arms"]["candidate"]["quiescence"]["count"], 1)
            self.assertEqual(
                report["arms"]["candidate"]["problems"][
                    "legacy-native-policy-unavailable"
                ],
                1,
            )
            original = candidate.read_text()
            for mutation, error in (
                ("finish", "accepted shutdown work did not finish before quiescence"),
                ("reject", "invalid shutdown post-seal rejection code"),
            ):
                with self.subTest(mutation=mutation):
                    receipt = json.loads(original)
                    raw = receipt["raw"]
                    if mutation == "finish":
                        event = next(
                            e for e in raw["events"] if e["status"] == "accepted"
                        )
                        event["finish_ns"] = raw["reclaimed_ns"] + 1
                        receipt["rows"][event["id"]]["terminal"] = event["finish_ns"]
                    else:
                        event = next(
                            e for e in raw["events"] if e.get("seal_phase") == "post"
                        )
                        event["rejection_code"] = 9999
                    candidate.write_text(json.dumps(receipt) + "\n")
                    result = audit()
                    self.assertEqual(result.returncode, 2)
                    self.assertIn(error, result.stderr)

    def test_shutdown_cutoff_without_a_held_callback_stays_partial(self):
        cpu = min(os.sched_getaffinity(0))
        binary = os.environ.get("SCHED_FLOW_PRESSURE_BINARY")
        if not binary:
            self.skipTest("set SCHED_FLOW_PRESSURE_BINARY to the installed consumer")
        common = ("--master", 43, "--pair", 0, "--blocks", 1)
        with tempfile.TemporaryDirectory() as output:
            paths = []
            for arm, mode in (("fixed", "shutdown"), ("candidate", "poll-quiescence")):
                result = command(
                    "native_blocks.py",
                    "development",
                    "shutdown",
                    "nominal",
                    binary,
                    *common,
                    "--deadline-ns",
                    15_000_000,
                    "--cpu",
                    cpu,
                    "--mode",
                    mode,
                    "--arm",
                    arm,
                    "--cutoff-ns",
                    1,
                )
                self.assertEqual(result.returncode, 1, result.stderr)
                receipt = json.loads(result.stdout)
                self.assertEqual(receipt["status"], "policy-not-exercised")
                self.assertIsNone(receipt["raw"]["held_callback_entered_ns"])
                self.assertTrue(
                    all(row["outcome"] == "unsubmitted" for row in receipt["rows"])
                )
                path = Path(output) / f"{arm}.ndjson"
                path.write_text(result.stdout)
                paths.append(path)
            result = command(
                "native_blocks.py",
                "audit",
                "shutdown",
                "nominal",
                *paths,
                *common,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(result.stdout)
            self.assertIsNone(report["contrast"])
            self.assertEqual(report["arms"]["candidate"]["quiescence"]["count"], 1)

            original = paths[1].read_text()
            for obligation in (0, 5):  # Quiescence or a pending provider close.
                receipt = json.loads(original)
                raw = receipt["raw"]
                point = raw["at_seal"]
                point["io_obligation_code"] = obligation
                point["execution_quiescent"] = obligation == 0
                if obligation == 0:
                    # The execution boundary can precede callback release and
                    # leaves the independently held page charged until reclaim.
                    raw["quiescent_ns"] = point["sample_ns"]
                    receipt["quiescence_ns"] = (
                        raw["quiescent_ns"] - raw["seal_start_ns"]
                    )
                paths[1].write_text(json.dumps(receipt) + "\n")
                valid = command(
                    "native_blocks.py", "audit", "shutdown", "nominal", *paths, *common
                )
                self.assertEqual(valid.returncode, 0, valid.stderr)
                self.assertEqual(
                    json.loads(valid.stdout)["arms"]["candidate"]["quiescence"][
                        "count"
                    ],
                    1,
                )

            for field, value in (
                ("active_flows", 1),
                ("validating", 1),
                ("root_publications_pending", True),
                ("managed_slot_occupied", True),
                ("cpu_work_pending", True),
                ("callback_retirement_pending", True),
                ("device_operations", 1),
                ("device_bytes", 1),
                ("io_obligation_code", 1),
                ("unfinished_runtime_offer", 1),
                ("unfinished_age_ns", 0),
            ):
                with self.subTest(field=field):
                    receipt = json.loads(original)
                    receipt["raw"]["at_seal"][field] = value
                    paths[1].write_text(json.dumps(receipt) + "\n")
                    invalid = command(
                        "native_blocks.py",
                        "audit",
                        "shutdown",
                        "nominal",
                        *paths,
                        *common,
                    )
                    self.assertEqual(invalid.returncode, 2)


if __name__ == "__main__":
    unittest.main()
