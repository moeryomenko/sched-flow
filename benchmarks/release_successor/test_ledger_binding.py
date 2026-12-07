import copy
import json
import runpy
import subprocess
import sys
import unittest
from pathlib import Path
from types import SimpleNamespace

from test_plan_binding import native_plan
import ledger_binding
import native_blocks
import sample_design
import whole_arm_descriptor

ROOT = Path(__file__).resolve().parents[1]


class LedgerBindingTest(unittest.TestCase):
    def test_import_preserves_sys_path(self):
        code = (
            "import sys; before = sys.path[:]; import ledger_binding; "
            "assert sys.path == before"
        )
        subprocess.run(
            [sys.executable, "-B", "-c", code],
            check=True,
            cwd=Path(__file__).resolve().parent,
        )

    def test_native_generator_families(self):
        # mixed represents mixed TS/VES; affine-chase is an additional CPU case.
        fixtures = (
            "scan",
            "chase",
            "affine-chase",
            "mixed",
            "file",
            "tcp",
            "cancel",
            "memory",
            "shutdown",
        )
        for fixture in fixtures:
            with self.subTest(fixture=fixture):
                cache = fixture == "scan" or fixture in native_blocks.CPU_CASES
                args = SimpleNamespace(
                    fixture=fixture,
                    load="nominal",
                    master=0,
                    pair=0,
                    blocks=2,
                    start=0,
                    deadline_ns=4_000_000,
                    count=None,
                    cutoff_ns=None,
                    cache="warm" if cache else None,
                    working_set="fits-llc" if cache else None,
                    llc_bytes=262144 if cache else None,
                    elements=None,
                    timeout_control=False,
                    no_observers=False,
                )
                records = list(native_blocks.ledger_stream(args))
                area = sample_design.geometry(
                    fixture, args.load, args.cache, args.working_set
                )
                geometry = dict(
                    fixture=fixture,
                    cache=args.cache,
                    working_set=args.working_set,
                    target_llc_bytes=args.llc_bytes,
                    elements=args.elements,
                    blocks=2,
                    offers_per_block=len(records[0]["ledger"]["offers"]),
                    cutoff_ns=area["cutoff_ns"],
                )
                controls = dict(deadline_ns=args.deadline_ns)
                build = dict(revision="1" * 40, tree="2" * 40, manifest_sha256="3" * 64)
                arms = {
                    name: dict(
                        binary_sha256="4" * 64,
                        requested=value,
                        effective={"policy": value},
                    )
                    for name, value in (("fixed", "base"), ("candidate", "test"))
                }
                descriptor = whole_arm_descriptor.describe(
                    adapter="native-blocks",
                    case=fixture,
                    load=args.load,
                    pair=args.pair,
                    order="fixed-first",
                    master=args.master,
                    geometry=geometry,
                    controls=controls,
                    build=build,
                    arms=arms,
                    ledgers=[r["ledger"] for r in records],
                )
                slot = dict(
                    seed=records[0]["seed"],
                    arm_descriptor=descriptor,
                    ledger_sha256=whole_arm_descriptor.commitment(descriptor),
                )
                frozen = SimpleNamespace(
                    descriptor=whole_arm_descriptor,
                    native=native_blocks,
                    design=sample_design,
                    adapters={
                        fixture: runpy.run_path(
                            str(ROOT / native_blocks.ADAPTERS[fixture])
                        )
                    },
                )
                result = ledger_binding.bind_slot(slot, records, frozen=frozen)
                sequence = whole_arm_descriptor.LedgerSequence(fixture)
                for record in records:
                    sequence.append(record["ledger"])
                self.assertEqual(
                    result, [digest.hex() for digest in sequence.effective]
                )
                with self.assertRaises(ValueError):
                    ledger_binding.bind_slot(
                        slot, list(reversed(records)), frozen=frozen
                    )

    def test_generator_and_tampering(self):
        frozen = SimpleNamespace(
            descriptor=whole_arm_descriptor,
            native=native_blocks,
            design=sample_design,
            adapters={
                "file": runpy.run_path(str(ROOT / native_blocks.ADAPTERS["file"]))
            },
        )
        plan, _, _ = native_plan("calibration")
        slot = plan["primary"][0]
        cmd = [
            sys.executable,
            str(ROOT / "sample-workloads/native_blocks.py"),
            "ledgers",
            "file",
            "nominal",
            "--master",
            "0",
            "--pair",
            "0",
            "--blocks",
            "2",
            "--deadline-ns",
            "4000000",
        ]
        # The fixture plan uses six offers, while the CLI uses frozen geometry.
        records = [
            json.loads(line) for line in subprocess.check_output(cmd).splitlines()
        ]
        record = records[0]
        from whole_arm_descriptor import describe, commitment

        d = slot["arm_descriptor"]
        d["geometry"]["offers_per_block"] = len(record["ledger"]["offers"])
        d["geometry"]["blocks"] = 2
        slot["arm_descriptor"] = describe(
            **{
                k: d[k]
                for k in (
                    "adapter",
                    "case",
                    "load",
                    "pair",
                    "order",
                    "master",
                    "geometry",
                    "controls",
                    "build",
                    "arms",
                )
            },
            ledgers=[r["ledger"] for r in records],
        )
        slot["ledger_sha256"] = commitment(slot["arm_descriptor"])
        result = ledger_binding.bind_slot(slot, records, frozen=frozen)
        self.assertEqual(len(result), 2)
        with self.assertRaises(ValueError):
            ledger_binding.bind_slot(slot, list(reversed(records)), frozen=frozen)
        for mutation in ("block", "seed", "ledger_sha256", "ledger"):
            bad = copy.deepcopy(record)
            if mutation == "ledger":
                bad["ledger"]["offers"][0]["offer_ns"] += 1
            elif mutation == "ledger_sha256":
                bad[mutation] = "0" * 64
            else:
                bad[mutation] += 1
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                ledger_binding.bind_slot(slot, [bad, records[1]], frozen=frozen)
        for records in ([], [record, record], records + records):
            with self.assertRaises(ValueError):
                ledger_binding.bind_slot(slot, records, frozen=frozen)


if __name__ == "__main__":
    unittest.main()
