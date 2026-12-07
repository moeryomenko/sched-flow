import copy
import json
import os
import subprocess
import unittest
from unittest.mock import patch

import file_arm
import native_file_cancel_binding as binding
import test_file_arm
import test_native_file_cancel_binding
from test_evidence_acceptance import SigningFixture


class FileArmRetentionTest(unittest.TestCase):
    def test_default_and_missing_coverage(self):
        args = test_file_arm.fixture()
        original = file_arm.assemble(**args)
        result = file_arm.assemble(**args, retention=True)
        for before, after in zip(original["slots"], result["slots"], strict=True):
            value = after.pop("retention")
            self.assertEqual(before, after)
            for arm in file_arm.ARMS:
                self.assertEqual(
                    value["arms"][arm],
                    dict(exact_blocks=0, blocks=1, peak_retained_bytes=None),
                )
        with self.assertRaises(ValueError):
            file_arm.assemble(**args, retention=1)

    def test_multiple_blocks_require_every_ordinal(self):
        args = test_file_arm.fixture()
        args["plan"]["geometry"]["blocks"] = 2
        args["limits"]["blocks"] *= 2
        args["limits"]["offers"] *= 2
        args["limits"]["duration_ns"] *= 2
        args["limits"]["file_bytes"] *= 2
        args["limits"]["record_bytes"] *= 2
        for i, slot in enumerate(args["plan"]["slots"]):
            slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
            args["ledger_pins"][i]["blocks"].append(args["ledger_pins"][i]["blocks"][0])
            for arm in file_arm.ARMS:
                for ordinal in range(2):
                    data = json.loads(args["captures"][i]["arms"][arm][0])
                    data["evidence_identity"] = str((i, arm, ordinal))
                    if not (i == 0 and arm == "fixed" and ordinal == 1):
                        data["retention_witness"] = {}
                    else:
                        data.pop("retention_witness", None)
                    raw = test_file_arm.encoded(data)
                    if ordinal == 0:
                        args["captures"][i]["arms"][arm][0] = raw
                        args["pins"][i]["arms"][arm][0] = test_file_arm.digest(raw)
                    else:
                        args["captures"][i]["arms"][arm].append(raw)
                        args["pins"][i]["arms"][arm].append(test_file_arm.digest(raw))
        with patch.object(
            file_arm.file_retention,
            "_inspect_audited",
            return_value={"peak_retained_bytes": 8192},
        ):
            result = file_arm.assemble(**args, retention=True)
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["fixed"],
            dict(exact_blocks=1, blocks=2, peak_retained_bytes=None),
        )
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["candidate"]["peak_retained_bytes"],
            8192,
        )
        self.assertEqual(
            result["slots"][1]["retention"]["arms"]["fixed"]["peak_retained_bytes"],
            8192,
        )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_FILE_RETENTION_BINARY"),
        "native FILE retention binary required",
    )
    def test_native_both_arms_ambiguity_and_tampering(self):
        binary = os.environ["SCHED_FLOW_FILE_RETENTION_BINARY"]
        args = test_file_arm.fixture()
        cpu = min(os.sched_getaffinity(0))
        args["controls"]["cpu"] = cpu
        args["plan"]["geometry"].update(placement=[cpu], measurement_ns=50000000)
        adapter = args["adapter"]
        launches = []
        for i, slot in enumerate(args["plan"]["slots"]):
            trace = adapter["generate"](
                "file",
                seed=29 + i,
                count=1,
                spacing_ns=1000000,
                window_ns=50000000,
                deadline_ns=15000000,
            )
            slot["blocks"][0]["trace"] = trace
            args["ledger_pins"][i]["blocks"][0] = test_file_arm.digest(
                file_arm._render(trace)
            )
            order = (
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            )
            for arm in order:
                mode = file_arm.CONTRAST[arm]
                raw = subprocess.run(
                    [binary, "file", mode, str(cpu), "--retention-witness"],
                    input=adapter["native_input"](trace),
                    text=True,
                    capture_output=True,
                    check=True,
                    timeout=15,
                ).stdout.encode()
                launches.append((slot["id"], arm))
                args["captures"][i]["arms"][arm][0] = raw
                args["pins"][i]["arms"][arm][0] = test_file_arm.digest(raw)
        self.assertEqual(
            launches,
            [
                (f"s{i}", arm)
                for i in range(6)
                for arm in (
                    ("fixed", "candidate") if i % 2 == 0 else ("candidate", "fixed")
                )
            ],
        )
        result = file_arm.assemble(**args, retention=True)
        for slot in result["slots"]:
            for arm in file_arm.ARMS:
                self.assertEqual(
                    slot["retention"]["arms"][arm]["peak_retained_bytes"], 8192
                )

        def update(change):
            data = json.loads(args["captures"][0]["arms"]["fixed"][0])
            change(data)
            raw = test_file_arm.encoded(data)
            args["captures"][0]["arms"]["fixed"][0] = raw
            args["pins"][0]["arms"]["fixed"][0] = test_file_arm.digest(raw)

        update(lambda x: x["retention_witness"].update(initial_after_ns=1))
        result = file_arm.assemble(**args, retention=True)
        self.assertIsNone(
            result["slots"][0]["retention"]["arms"]["fixed"]["peak_retained_bytes"]
        )
        self.assertEqual(
            result["slots"][0]["retention"]["arms"]["candidate"]["peak_retained_bytes"],
            8192,
        )
        update(lambda x: x["retention_witness"].update(initial_bytes=4096))
        with self.assertRaises(ValueError):
            file_arm.assemble(**args, retention=True)


class SignedFileRetentionTest(SigningFixture, unittest.TestCase):
    make_family = test_native_file_cancel_binding.SignedFileCancelTest.make_family
    materialize = test_native_file_cancel_binding.SignedFileCancelTest.materialize
    resolve = test_native_file_cancel_binding.SignedFileCancelTest.resolve
    resign_descriptor = (
        test_native_file_cancel_binding.SignedFileCancelTest.resign_descriptor
    )

    def test_signed_forwarding_and_cancel_rejection(self):
        for kind in ("file", "cancel"):
            signed, sample = self.make_family(kind)
            self.materialize(signed, sample)
            snapshots = self.resolve(signed, sample)
            options = dict(
                file_adapter=signed["file_adapter"],
                cancel_pressure=signed["cancel_pressure"],
                native_blocks=sample.get("native_blocks"),
                native_policy=sample.get("native_policy"),
                expected_controls=sample["controls"],
                expected_contrast=sample["contrast"],
                file_retention=True,
            )
            values = (
                sample["plan"],
                sample["limits"],
                sample["ledger_pins"],
                snapshots["cells"][0]["pins"],
                snapshots["cells"][0]["captures"],
                sample["budget"],
            )
            if kind == "cancel":
                with self.assertRaises(ValueError):
                    binding.assemble(*values, **options)
            else:
                result = binding.assemble(*values, **options)
                self.assertIsNone(
                    result["slots"][0]["retention"]["arms"]["fixed"][
                        "peak_retained_bytes"
                    ]
                )
