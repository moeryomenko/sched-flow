import copy
import hashlib
import json
import os
import tempfile
import unittest
from unittest import mock
from pathlib import Path

import scoring
import role_resolution
import shutil
from test_plan_binding import prepare, score
from test_whole_arm_score import fixture


def encoded(value):
    return json.dumps(value, default=float).encode()


def digest(value):
    return hashlib.sha256(value).hexdigest()


class CellReplayTest(unittest.TestCase):
    def test_index_bindings_rejected_before_replay(self):
        keys = [("scan", "a", "load"), ("chase", "b", "load")]
        cells = [dict(zip(("family", "case", "load"), key)) for key in keys]
        manifest = encoded(dict(format="release-calibration-manifest-v3", cells=cells))
        manifest_hash = digest(manifest)
        descriptors = [
            encoded(dict(cell, phase="calibration", manifest_sha256=manifest_hash))
            for cell in cells
        ]
        pins = [digest(raw) for raw in descriptors]
        index = encoded(
            dict(
                format="release-evidence-index-v3",
                manifest_sha256=manifest_hash,
                entries=[dict(path=str(i), sha256=pin) for i, pin in enumerate(pins)],
            )
        )
        inputs = [
            dict(
                cell=cell,
                expected_cell=key,
                phase="calibration",
                manifest_sha256=manifest_hash,
                evidence_bytes=raw,
                evidence_sha256=pin,
            )
            for cell, key, raw, pin in zip(cells, keys, descriptors, pins)
        ]
        args = dict(
            scorer=score,
            manifest_bytes=manifest,
            manifest_sha256=manifest_hash,
            index_bytes=index,
            index_sha256=digest(index),
            phase="calibration",
            expected_cells=keys,
            descriptor_sha256s=pins,
            cell_inputs=inputs,
        )
        with mock.patch.object(
            scoring, "replay_cell", side_effect=["first", "second"]
        ) as replay:
            self.assertEqual(
                list(scoring.replay_indexed_cells(**args).values()), ["first", "second"]
            )
            self.assertEqual(
                [call.kwargs["expected_cell"] for call in replay.call_args_list], keys
            )
        for altered_pins in (pins[:1], pins + ["f" * 64], [pins[0], pins[0]]):
            altered_index = encoded(
                dict(
                    format="release-evidence-index-v3",
                    manifest_sha256=manifest_hash,
                    entries=[
                        dict(path=str(i), sha256=pin)
                        for i, pin in enumerate(altered_pins)
                    ],
                )
            )
            with self.subTest(altered_pins=altered_pins), mock.patch.object(
                scoring, "replay_cell"
            ) as replay:
                with self.assertRaises(ValueError):
                    scoring.replay_indexed_cells(
                        **(
                            args
                            | {
                                "index_bytes": altered_index,
                                "index_sha256": digest(altered_index),
                                "descriptor_sha256s": altered_pins,
                            }
                        )
                    )
                replay.assert_not_called()
        for change in (
            {"index_sha256": "0" * 64},
            {"manifest_sha256": "0" * 64},
            {"descriptor_sha256s": pins[::-1]},
            {"descriptor_sha256s": pins[:1]},
            {"expected_cells": keys[::-1]},
            {"cell_inputs": inputs[::-1]},
            {"cell_inputs": inputs[:1]},
            {"phase": "held-out"},
            {
                "cell_inputs": [
                    inputs[0],
                    inputs[1] | {"evidence_bytes": descriptors[0]},
                ]
            },
        ):
            with self.subTest(change=change), mock.patch.object(
                scoring, "replay_cell"
            ) as replay:
                with self.assertRaises(ValueError):
                    scoring.replay_indexed_cells(**(args | change))
                replay.assert_not_called()

    def test_accepted_matrix_preflights_every_binding(self):
        keys = [("scan", "a", "load"), ("chase", "b", "load")]
        cells = [
            dict(zip(("family", "case", "load"), key), score_plan_sha256="c" * 64)
            for key in keys
        ]
        scope = {"test": 1}
        capture = {"host": "trusted"}
        attempt = dict(
            slot_id="s",
            order="fixed-first",
            descriptor_sha256="d" * 64,
            fixed_sha256="e" * 64,
            candidate_sha256=None,
        )
        descriptors = [
            encoded(
                dict(
                    cell,
                    artifact_scope=scope,
                    capture_scope=capture,
                    qualification_sha256=None,
                    receipts_sha256="f" * 64,
                    attempts=[attempt],
                )
            )
            for cell in cells
        ]
        manifest = encoded(dict(cells=cells))
        index = encoded(dict(entries=[dict(sha256=digest(raw)) for raw in descriptors]))
        trust = encoded(
            dict(phase_manifest_sha256=digest(manifest), build_receipt_sha256="b" * 64)
        )
        accepted = (
            b"request",
            manifest,
            b"accept",
            b"owner",
            b"custodian",
            index,
            descriptors,
        )
        binding = dict(
            capture_scope=capture,
            capture_pins={("s", "fixed"): "e" * 64, ("s", "candidate"): None},
            arm_binary_roles={},
            max_capture_bytes=10,
            max_total_bytes=20,
        )
        args = dict(
            scorer=score,
            trust_bytes=trust,
            expected_trust_sha256="a" * 64,
            expected_mode="synthetic",
            expected_phase="calibration",
            now_ns=1,
            expected_original_request_sha256="0" * 64,
            expected_cells=keys,
            build=None,
            artifact_scope=scope,
            cell_bindings={key: copy.deepcopy(binding) for key in keys},
        )
        resolver = object.__new__(role_resolution.RoleResolver)
        with mock.patch.object(
            resolver, "validate_evidence_acceptance", return_value=accepted
        ), mock.patch.object(
            resolver, "resolve_replay_inputs", return_value=(b"plan", b"{}")
        ), mock.patch.object(
            scoring, "validate_score_plan", return_value={}
        ), mock.patch.object(
            scoring, "validate_evidence", return_value=[]
        ), mock.patch.object(
            resolver, "replay_cell", side_effect=["first", "second"]
        ) as replay:
            self.assertEqual(
                list(resolver.replay_accepted_cells(**args).values()),
                ["first", "second"],
            )
            self.assertEqual(
                [call.kwargs["expected_cell"] for call in replay.call_args_list], keys
            )
            self.assertTrue(
                all(call.kwargs["synthetic_test"] for call in replay.call_args_list)
            )
        changes = [
            {keys[0]: binding},
            {**args["cell_bindings"], ("extra", "x", "x"): binding},
            {**args["cell_bindings"], keys[1]: binding | {"synthetic_test": True}},
            {**args["cell_bindings"], keys[1]: binding | {"capture_pins": {}}},
            {
                **args["cell_bindings"],
                keys[1]: binding | {"capture_scope": {"host": "other"}},
            },
        ]
        for bindings in changes:
            with self.subTest(bindings=bindings), mock.patch.object(
                resolver, "validate_evidence_acceptance", return_value=accepted
            ), mock.patch.object(
                resolver, "resolve_replay_inputs", return_value=(b"plan", b"{}")
            ), mock.patch.object(
                scoring, "validate_score_plan", return_value={}
            ), mock.patch.object(
                scoring, "validate_evidence", return_value=[]
            ), mock.patch.object(
                resolver, "replay_cell"
            ) as replay:
                with self.assertRaises(ValueError):
                    resolver.replay_accepted_cells(
                        **(args | {"cell_bindings": bindings})
                    )
                replay.assert_not_called()
        with mock.patch.object(
            resolver, "validate_evidence_acceptance", return_value=accepted
        ), mock.patch.object(
            resolver, "resolve_replay_inputs", return_value=(b"plan", b"{}")
        ), mock.patch.object(
            scoring, "validate_score_plan", return_value={}
        ), mock.patch.object(
            scoring, "validate_evidence", side_effect=[[], ["attempt plan mismatch"]]
        ), mock.patch.object(
            resolver, "replay_cell"
        ) as replay:
            with self.assertRaises(ValueError):
                resolver.replay_accepted_cells(**args)
            replay.assert_not_called()

    def test_synthetic_frozen_scorer_and_independent_pins(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            plan, receipts = fixture(directory, count=1, repeats=6, reserves=0)
            _, cell = prepare()
            plan_bytes = encoded(plan)
            plan_hash = digest(plan_bytes)
            cell.update(
                score_plan_sha256=plan_hash,
                geometry=plan["primary"][0]["arm_descriptor"]["geometry"],
                controls=plan["settings"],
                classes=plan["classes"],
                objective=plan["objective"],
            )
            receipts["plan_sha256"] = plan_hash
            receipts_bytes = encoded(receipts)
            artifact = {
                "revision": "x",
                "tree": "y",
                "binaries": {},
                "dependencies": {},
            }
            capture = dict(
                host_id="host",
                boot_id="boot",
                cgroup_id="group",
                cpus=[1, 2],
                memory_max_bytes=1,
                memory_swap_max_bytes=0,
                scratch_max_bytes=1,
                network="none",
            )
            pins = {
                (s["id"], arm): receipts["pairs"]
                .get(s["id"], {})
                .get(arm, {})
                .get("sha256")
                for s in plan["primary"]
                for arm in ("fixed", "candidate")
            }
            evidence = dict(
                format="release-evidence-v3",
                family=cell["family"],
                case=cell["case"],
                load=cell["load"],
                phase="calibration",
                score_plan_sha256=plan_hash,
                receipts_sha256=digest(receipts_bytes),
                qualification_sha256=None,
                build_receipt_sha256="b" * 64,
                manifest_sha256="a" * 64,
                artifact_scope=artifact,
                capture_scope=capture,
                attempts=[
                    dict(
                        slot_id=s["id"],
                        order=s["order"],
                        descriptor_sha256=s["ledger_sha256"],
                        fixed_sha256=pins[(s["id"], "fixed")],
                        candidate_sha256=pins[(s["id"], "candidate")],
                    )
                    for s in plan["primary"]
                ],
            )
            evidence_bytes = encoded(evidence)
            fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
            try:
                args = dict(
                    scorer=score,
                    evidence_bytes=evidence_bytes,
                    evidence_sha256=digest(evidence_bytes),
                    plan_bytes=plan_bytes,
                    plan_sha256=plan_hash,
                    receipts_bytes=receipts_bytes,
                    receipts_sha256=digest(receipts_bytes),
                    cell=cell,
                    phase="calibration",
                    expected_cell=(cell["family"], cell["case"], cell["load"]),
                    manifest_sha256="a" * 64,
                    build_receipt_sha256="b" * 64,
                    build=None,
                    artifact_scope=artifact,
                    capture_scope=capture,
                    arm_binary_roles={},
                    directory_fd=fd,
                    capture_pins=pins,
                    max_capture_bytes=1000000,
                    max_total_bytes=20000000,
                    synthetic_test=True,
                )
                report = scoring.replay_cell(**args)
                nested = directory / "nested" / "receipts-dir"
                nested.mkdir(parents=True)
                for receipt in receipts["pairs"].values():
                    for arm in ("fixed", "candidate"):
                        if arm in receipt:
                            source = receipt[arm]["path"]
                            target = nested / source
                            target.parent.mkdir(parents=True, exist_ok=True)
                            shutil.copyfile(directory / source, target)
                (nested / "receipts.json").write_bytes(receipts_bytes)
                (directory / "plan.json").write_bytes(plan_bytes)
                (directory / "evidence.json").write_bytes(evidence_bytes)
                identity = args["expected_cell"]
                entries = [
                    dict(
                        role=role_resolution.cell_role(kind, *identity),
                        sha256=pin,
                        path=path,
                    )
                    for kind, pin, path in (
                        ("evidence", digest(evidence_bytes), "evidence.json"),
                        ("score-plan", plan_hash, "plan.json"),
                        (
                            "receipts",
                            digest(receipts_bytes),
                            "nested/receipts-dir/receipts.json",
                        ),
                    )
                ]
                role_map = encoded(dict(format="release-inputs-v3", objects=entries))

                def resolver():
                    return role_resolution.RoleResolver(
                        fd,
                        role_map,
                        max_map_bytes=100000,
                        max_file_bytes=1000000,
                        max_total_bytes=4000000,
                    )

                role_args = {
                    key: args[key]
                    for key in (
                        "scorer",
                        "cell",
                        "phase",
                        "expected_cell",
                        "manifest_sha256",
                        "build_receipt_sha256",
                        "build",
                        "artifact_scope",
                        "capture_scope",
                        "arm_binary_roles",
                        "capture_pins",
                        "max_capture_bytes",
                        "max_total_bytes",
                        "synthetic_test",
                    )
                }
                role_args.update(
                    descriptor_bytes=evidence_bytes,
                    descriptor_sha256=digest(evidence_bytes),
                )
                self.assertEqual(resolver().replay_cell(**role_args), report)
                with self.assertRaises(ValueError):
                    resolver().replay_cell(
                        **(role_args | {"descriptor_sha256": "0" * 64})
                    )
                # A symlinked receipts parent must never redirect capture resolution.
                (directory / "nested").rename(directory / "original")
                (directory / "nested").symlink_to(
                    directory / "original", target_is_directory=True
                )
                with self.assertRaises((ValueError, OSError)):
                    resolver().replay_cell(**role_args)
                (directory / "nested").unlink()
                (directory / "original").rename(directory / "nested")
                manifest = encoded(
                    {"format": "release-calibration-manifest-v3", "cells": [cell]}
                )
                index = encoded(
                    {
                        "format": "release-evidence-index-v3",
                        "manifest_sha256": digest(manifest),
                        "entries": [
                            {"path": "descriptor", "sha256": digest(evidence_bytes)}
                        ],
                    }
                )
                # Descriptor binds the actual independently pinned manifest bytes.
                evidence["manifest_sha256"] = digest(manifest)
                indexed_evidence = encoded(evidence)
                index = encoded(
                    {
                        "format": "release-evidence-index-v3",
                        "manifest_sha256": digest(manifest),
                        "entries": [
                            {"path": "descriptor", "sha256": digest(indexed_evidence)}
                        ],
                    }
                )
                indexed_args = args | {
                    "manifest_sha256": digest(manifest),
                    "evidence_bytes": indexed_evidence,
                    "evidence_sha256": digest(indexed_evidence),
                }
                indexed_args.pop("scorer")
                result = scoring.replay_indexed_cells(
                    scorer=score,
                    manifest_bytes=manifest,
                    manifest_sha256=digest(manifest),
                    index_bytes=index,
                    index_sha256=digest(index),
                    phase="calibration",
                    expected_cells=[args["expected_cell"]],
                    descriptor_sha256s=[digest(indexed_evidence)],
                    cell_inputs=[indexed_args],
                )
                self.assertEqual(
                    result[args["expected_cell"]]["format"], "paired-score-report-v1"
                )
                evidence["manifest_sha256"] = "a" * 64
                self.assertEqual(
                    report,
                    scoring.score_verified_spool(
                        score,
                        scoring.validate_score_plan(
                            score,
                            plan_bytes,
                            plan_hash,
                            cell,
                            "calibration",
                            args["expected_cell"],
                            None,
                            synthetic_test=True,
                        ),
                        receipts,
                        fd,
                        {
                            key: value
                            for key, value in pins.items()
                            if value is not None
                        },
                        1000000,
                        20000000,
                    ),
                )
                self.assertEqual(report["format"], "paired-score-report-v1")
                key = args["expected_cell"]
                report_bytes = encoded(report)
                matrix = dict(
                    format="release-score-v3",
                    manifest_sha256="a" * 64,
                    evidence_index_sha256="c" * 64,
                    status="inconclusive",
                    cells=[
                        dict(
                            family=key[0],
                            case=key[1],
                            load=key[2],
                            status="inconclusive",
                            report_sha256=digest(report_bytes),
                            reasons=[],
                        )
                    ],
                )

                def check(m, raw=report_bytes, replay=report, outcome=None):
                    body = encoded(m)
                    return scoring.validate_report_bindings(
                        body,
                        digest(body),
                        "a" * 64,
                        "c" * 64,
                        [key],
                        {key: (digest(raw), raw)},
                        {key: replay},
                        {
                            key: (
                                outcome
                                if outcome is not None
                                else {"status": "inconclusive", "reasons": []}
                            )
                        },
                    )

                self.assertEqual(check(matrix), matrix)
                moved = copy.deepcopy(report)
                arm = moved["primary"][0]["arms"]["fixed"]
                arm["path"] = "other/capture"
                moved_bytes = encoded(moved)
                moved_matrix = copy.deepcopy(matrix)
                moved_matrix["cells"][0]["report_sha256"] = digest(moved_bytes)
                self.assertEqual(check(moved_matrix, moved_bytes), moved_matrix)
                for mutate in (
                    lambda x: x.update(status="pass"),
                    lambda x: x["cells"][0].update(load="wrong"),
                    lambda x: x["cells"][0].update(report_sha256="0" * 64),
                    lambda x: x.update(extra=True),
                    lambda x: x.update(evidence_index_sha256="0" * 64),
                ):
                    bad_matrix = copy.deepcopy(matrix)
                    mutate(bad_matrix)
                    with self.assertRaises(ValueError):
                        check(bad_matrix)
                false_pass = copy.deepcopy(matrix)
                false_pass["status"] = false_pass["cells"][0]["status"] = "pass"
                with self.assertRaises(ValueError):
                    check(false_pass)
                with self.assertRaises(ValueError):
                    check(false_pass, outcome={"status": "pass", "reasons": []})
                swapped_reasons = copy.deepcopy(matrix)
                swapped_reasons["cells"][0]["reasons"] = ["substituted"]
                with self.assertRaises(ValueError):
                    check(swapped_reasons)
                changed = copy.deepcopy(report)
                changed["primary"][0]["arms"]["fixed"]["path"] = "other"
                changed["primary"][0]["arms"]["fixed"]["sha256"] = "0" * 64
                changed_bytes = encoded(changed)
                changed_matrix = copy.deepcopy(matrix)
                changed_matrix["cells"][0]["report_sha256"] = digest(changed_bytes)
                with self.assertRaises(ValueError):
                    check(changed_matrix, changed_bytes)
                hard = copy.deepcopy(report)
                hard["adapter"] = "native-blocks"
                hard_arm = hard["primary"][0]["arms"]["fixed"]
                hard_arm["matched"] = True
                hard_arm["hard_failures"] = ["hard failure"]
                hard_bytes = encoded(hard)
                hard_matrix = copy.deepcopy(matrix)
                hard_matrix["cells"][0]["report_sha256"] = digest(hard_bytes)
                with self.assertRaises(ValueError):
                    check(hard_matrix, hard_bytes, hard)
                hard_matrix["status"] = hard_matrix["cells"][0]["status"] = "fail"
                self.assertEqual(
                    check(
                        hard_matrix, hard_bytes, hard, {"status": "fail", "reasons": []}
                    ),
                    hard_matrix,
                )
                hard["adapter"] = "synthetic-blocks"
                hard_bytes = encoded(hard)
                hard_matrix["cells"][0]["report_sha256"] = digest(hard_bytes)
                hard_matrix["status"] = hard_matrix["cells"][0]["status"] = (
                    "inconclusive"
                )
                self.assertEqual(check(hard_matrix, hard_bytes, hard), hard_matrix)
                duplicate = report_bytes[:-1] + b', "format": "paired-score-report-v1"}'
                duplicate_matrix = copy.deepcopy(matrix)
                duplicate_matrix["cells"][0]["report_sha256"] = digest(duplicate)
                with self.assertRaises(ValueError):
                    check(duplicate_matrix, duplicate)
                self.assertEqual(report["release_status"], "inconclusive")
                utf16 = json.dumps(evidence).encode("utf-16")
                with self.assertRaises(ValueError):
                    scoring.replay_cell(
                        **(
                            args
                            | {
                                "evidence_bytes": utf16,
                                "evidence_sha256": digest(utf16),
                            }
                        )
                    )
                for key in ("evidence_sha256", "plan_sha256", "receipts_sha256"):
                    with self.subTest(key=key), self.assertRaises(ValueError):
                        scoring.replay_cell(**(args | {key: "0" * 64}))
                bad = dict(pins)
                bad.pop(next(iter(bad)))
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(args | {"capture_pins": bad}))
                for key, value in (
                    ("host_id", "INVALID"),
                    ("boot_id", ""),
                    ("cpus", [2, 1]),
                    ("cpus", [1, 1]),
                    ("cpus", [True]),
                    ("memory_max_bytes", -1),
                    ("scratch_max_bytes", True),
                    ("network", "private-netns-ipv4-loopback"),
                    ("unknown", 1),
                ):
                    bad_scope = dict(capture, **{key: value})
                    changed = dict(evidence, capture_scope=bad_scope)
                    raw_evidence = encoded(changed)
                    with self.subTest(key=key, value=value), self.assertRaises(
                        ValueError
                    ):
                        scoring.replay_cell(
                            **(
                                args
                                | {
                                    "capture_scope": bad_scope,
                                    "evidence_bytes": raw_evidence,
                                    "evidence_sha256": digest(raw_evidence),
                                }
                            )
                        )
                tcp_scope = dict(capture, network="private-netns-ipv4-loopback")
                tcp_evidence = dict(
                    evidence, family="ordinary-tcp", capture_scope=tcp_scope
                )
                tcp_raw = encoded(tcp_evidence)
                tcp_args = args | {
                    "cell": dict(cell, family="ordinary-tcp"),
                    "expected_cell": ("ordinary-tcp", cell["case"], cell["load"]),
                    "capture_scope": tcp_scope,
                    "evidence_bytes": tcp_raw,
                    "evidence_sha256": digest(tcp_raw),
                }
                self.assertEqual(
                    scoring.replay_cell(**tcp_args)["format"], "paired-score-report-v1"
                )
                tcp_evidence["capture_scope"] = capture
                tcp_raw = encoded(tcp_evidence)
                with self.assertRaises(ValueError):
                    scoring.replay_cell(
                        **(
                            tcp_args
                            | {
                                "capture_scope": capture,
                                "evidence_bytes": tcp_raw,
                                "evidence_sha256": digest(tcp_raw),
                            }
                        )
                    )
                slot = plan["primary"][0]["id"]
                missing_receipts = copy.deepcopy(receipts)
                del missing_receipts["pairs"][slot]["candidate"]
                missing_raw = encoded(missing_receipts)
                missing_pins = dict(pins)
                missing_pins[(slot, "candidate")] = None
                missing_evidence = copy.deepcopy(evidence)
                missing_evidence["receipts_sha256"] = digest(missing_raw)
                missing_evidence["attempts"][0]["candidate_sha256"] = None
                missing_evidence_raw = encoded(missing_evidence)
                missing_args = args | {
                    "receipts_bytes": missing_raw,
                    "receipts_sha256": digest(missing_raw),
                    "evidence_bytes": missing_evidence_raw,
                    "evidence_sha256": digest(missing_evidence_raw),
                    "capture_pins": missing_pins,
                }
                missing_report = scoring.replay_cell(**missing_args)
                self.assertEqual(missing_report["status"], "inconclusive")
                self.assertEqual(missing_report["primary"][0]["id"], slot)
                self.assertIn(
                    "candidate: capture unavailable",
                    missing_report["primary"][0]["reasons"],
                )
                with self.assertRaises(ValueError):
                    scoring.replay_cell(**(missing_args | {"capture_pins": pins}))
                bad_receipts = dict(receipts, extra=True)
                raw = encoded(bad_receipts)
                with self.assertRaises(ValueError):
                    scoring.replay_cell(
                        **(
                            args
                            | {"receipts_bytes": raw, "receipts_sha256": digest(raw)}
                        )
                    )
            finally:
                os.close(fd)


if __name__ == "__main__":
    unittest.main()
