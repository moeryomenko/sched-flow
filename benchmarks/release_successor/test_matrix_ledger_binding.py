import copy
import hashlib
import runpy
import unittest
from pathlib import Path
from types import SimpleNamespace

from test_plan_binding import native_plan, check
import matrix_ledger_binding
import native_blocks
import sample_design
import whole_arm_descriptor


class MatrixLedgerBindingTest(unittest.TestCase):
    def setUp(self):
        plan, cell, build = native_plan("calibration")
        self.plan = check(plan, cell, synthetic=False, build=build)
        self.cell = ("file", "file", "nominal")
        adapter = runpy.run_path(
            str(Path(__file__).resolve().parents[1] / native_blocks.ADAPTERS["file"])
        )
        self.frozen = SimpleNamespace(
            descriptor=whole_arm_descriptor,
            native=native_blocks,
            design=sample_design,
            adapters={"file": adapter},
        )
        records, pairs, observations = {}, [], {}
        for i, slot in enumerate(self.plan["primary"]):
            d = slot["arm_descriptor"]
            args = SimpleNamespace(
                fixture="file",
                load="nominal",
                deadline_ns=4_000_000,
                count=6,
                cutoff_ns=d["geometry"]["cutoff_ns"],
                elements=None,
                timeout_control=False,
                no_observers=False,
            )
            ledger, _ = native_blocks.prepare(
                args,
                adapter,
                sample_design.geometry("file", "nominal", None, None),
                slot["seed"],
                slot["seed"],
            )
            records[slot["id"]] = [
                dict(
                    fixture="file",
                    load="nominal",
                    cache=None,
                    working_set=None,
                    pair=d["pair"],
                    block=0,
                    seed=slot["seed"],
                    ledger=ledger,
                    ledger_sha256=whole_arm_descriptor.commitment(ledger),
                )
            ]
            seq = whole_arm_descriptor.LedgerSequence("file")
            seq.append(ledger)
            effective = hashlib.sha256(seq.effective[0]).hexdigest()
            arms, obs = {}, {}
            for j, arm in enumerate(
                ("fixed", "candidate")
                if slot["order"] == "fixed-first"
                else ("candidate", "fixed")
            ):
                start = i * 100 + j * 20 + 1
                arms[arm] = dict(
                    matched=True,
                    observed_effective_work_sha256=effective,
                    started_monotonic_ns=start,
                    finished_monotonic_ns=start + 10,
                )
                obs[arm] = [
                    dict(
                        host_id="h",
                        boot_id="b",
                        process_id=f"{i}-{arm}",
                        start_ns=start,
                        end_ns=start + 10,
                    )
                ]
            pairs.append(dict(slot, arms=arms))
            observations[slot["id"]] = obs
        self.plans = {self.cell: self.plan}
        self.snapshots = {self.cell: records}
        self.reports = {
            self.cell: dict(
                adapter="native-blocks",
                case="file",
                load="nominal",
                primary=pairs,
                reserve=[],
            )
        }
        self.observations = {self.cell: observations}

    def run_check(self):
        return matrix_ledger_binding.check_matrix_ledger_independence(
            [self.cell],
            self.plans,
            self.snapshots,
            self.reports,
            self.observations,
            frozenset(),
            frozen=self.frozen,
        )

    def test_native_ledger_binding(self):
        self.assertEqual(self.run_check(), [])

    def test_missing_reused_swapped_or_substituted_report(self):
        for mutation in ("missing", "reused", "swapped", "descriptor", "digest"):
            with self.subTest(mutation=mutation):
                original = copy.deepcopy(self.reports)
                pairs = self.reports[self.cell]["primary"]
                if mutation == "missing":
                    pairs.pop()
                elif mutation == "reused":
                    pairs[1] = copy.deepcopy(pairs[0])
                elif mutation == "swapped":
                    pairs[0], pairs[1] = pairs[1], pairs[0]
                elif mutation == "descriptor":
                    pairs[0]["arm_descriptor"]["master"] += 1
                else:
                    pairs[0]["ledger_sha256"] = "0" * 64
                with self.assertRaises(ValueError):
                    self.run_check()
                self.reports = original

    def test_unused_reserve_cannot_hide_a_capture(self):
        slot = self.plan["primary"].pop()
        pair = self.reports[self.cell]["primary"].pop()
        self.plan["reserve"].append(slot)
        self.reports[self.cell]["reserve"].append(pair)
        self.observations[self.cell].pop(slot["id"])
        unused = frozenset({(self.cell, slot["id"])})

        def check_unused():
            return matrix_ledger_binding.check_matrix_ledger_independence(
                [self.cell],
                self.plans,
                self.snapshots,
                self.reports,
                self.observations,
                unused,
                frozen=self.frozen,
            )

        with self.assertRaises(ValueError):
            check_unused()
        pair["arms"] = {}
        pair["status"] = "missing"
        self.assertEqual(check_unused(), [])
        pair["sources"] = {"fixed": "capture"}
        with self.assertRaises(ValueError):
            check_unused()

    def test_missing_and_malformed_inputs(self):
        self.snapshots[self.cell].pop("p0")
        with self.assertRaises(ValueError):
            self.run_check()
        self.plans[self.cell] = None
        with self.assertRaises(ValueError):
            self.run_check()


if __name__ == "__main__":
    unittest.main()
