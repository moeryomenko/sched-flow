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
        code = ("import sys; before = sys.path[:]; import ledger_binding; "
                "assert sys.path == before")
        subprocess.run([sys.executable, "-B", "-c", code], check=True,
                       cwd=Path(__file__).resolve().parent)

    def test_generator_and_tampering(self):
        frozen = SimpleNamespace(descriptor=whole_arm_descriptor, native=native_blocks,
                                 design=sample_design, adapters={"file": runpy.run_path(
                                     str(ROOT / native_blocks.ADAPTERS["file"]))})
        plan, _, _ = native_plan("calibration")
        slot = plan["primary"][0]
        cmd = [sys.executable, str(ROOT / "sample-workloads/native_blocks.py"),
               "ledgers", "file", "nominal", "--master", "0", "--pair", "0",
               "--blocks", "2", "--deadline-ns", "4000000"]
        # The fixture plan uses six offers, while the CLI uses frozen geometry.
        records = [json.loads(line) for line in subprocess.check_output(cmd).splitlines()]
        record = records[0]
        from whole_arm_descriptor import describe, commitment
        d = slot["arm_descriptor"]
        d["geometry"]["offers_per_block"] = len(record["ledger"]["offers"])
        d["geometry"]["blocks"] = 2
        slot["arm_descriptor"] = describe(**{k: d[k] for k in ("adapter", "case", "load", "pair", "order", "master", "geometry", "controls", "build", "arms")}, ledgers=[r["ledger"] for r in records])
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
