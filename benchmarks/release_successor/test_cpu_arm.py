import copy
import hashlib
import json
from pathlib import Path
import runpy
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import cpu_arm
import cpu_input
import cpu_projection

BENCH = Path(__file__).resolve().parents[1]
CPU = runpy.run_path(str(BENCH / "cpu-workloads" / "cpu_workloads.py"))


def digest(value):
    return hashlib.sha256(value).hexdigest()


def fixture(family="chase"):
    slots, ledger_pins, pins, captures = [], [], [], []
    affine = family == "affine-chase"
    size = 4097 if affine else 64
    controls = dict(
        cpu=0,
        producer_cpu=1,
        cache="warm",
        working_set="fits-llc",
        target_llc_bytes=65536 if affine else 1024,
        pause_ns=0,
        line_bytes=64,
        max_elements=size,
    )
    contrast = dict(
        fixed=dict(mode="fixed", prefetch="demand"),
        candidate=dict(mode="fixed", prefetch="next"),
    )
    for i in range(6):
        trace = CPU["generate"](
            SimpleNamespace(
                workload=family,
                seed=i + 1,
                count=4,
                window_ns=100,
                spacing_ns=10,
                deadline_ns=10,
                table_elements=size,
                chains=2,
                hops=3,
                mix_seed=None,
            )
        )
        identity = dict(
            id=f"slot-{i}",
            coordinate=i,
            order="fixed-first" if i % 2 == 0 else "candidate-first",
        )
        slots.append(dict(identity, blocks=[dict(trace=trace)]))
        ledger_pins.append(dict(identity, blocks=[digest(cpu_arm._render(trace))]))
        arms = {
            arm: [
                json.dumps(
                    dict(topology=dict(llc=dict(line_bytes=64)), tag=[i, arm])
                ).encode()
            ]
            for arm in cpu_arm.ARMS
        }
        captures.append(dict(identity, arms=arms))
        pins.append(
            dict(identity, arms={arm: [digest(arms[arm][0])] for arm in cpu_arm.ARMS})
        )
    geometry = dict(
        blocks=1,
        offers_per_block=(
            {"ves": 4}
            if family == "chase"
            else (
                {"affine": 2, "ves": 1, "background": 1}
                if affine
                else {"ts": 2, "ves": 2}
            )
        ),
        warmup_ns=1,
        measurement_ns=100,
        drain_ns=1,
        quiescence_ns=1,
        placement=[0, 1],
        file_bytes=100000,
        record_bytes=100000,
        memory_bytes=100000,
        scratch_bytes=200000 if affine else 100000,
    )
    plan = dict(
        version=1,
        phase="calibration",
        cell=[
            "chase" if family in ("chase", "affine-chase") else "mixed-ts-ves",
            "affine-chase/warm/fits-llc" if affine else "case",
            "nominal",
        ],
        geometry=geometry,
        slots=slots,
    )
    limits = dict(
        blocks=6,
        offers=24,
        duration_ns=10000,
        file_bytes=600000,
        record_bytes=600000,
        memory_bytes=100000,
        scratch_bytes=200000 if affine else 100000,
    )
    return plan, limits, ledger_pins, pins, captures, 1000000, controls, contrast


class Blocks:
    def read_json(self, raw, *, strict_numbers):
        return json.loads(raw)


def assemble(values):
    return cpu_arm.assemble(*values, adapter=CPU, native_blocks=Blocks())


class CpuArmTests(unittest.TestCase):
    def test_paired_audit_calls_for_both_families(self):
        for family in ("chase", "mixed", "affine-chase"):
            with self.subTest(family=family), patch.object(
                cpu_input, "inspect", return_value={"status": "captured"}
            ) as inspect:
                result = assemble(fixture(family))
                self.assertEqual(len(result["slots"]), 6)
                self.assertEqual(inspect.call_count, 12)
                for i in range(0, 12, 2):
                    self.assertNotEqual(
                        inspect.call_args_list[i].kwargs["requested"],
                        inspect.call_args_list[i + 1].kwargs["requested"],
                    )

    def test_affine_case_and_payload_bound(self):
        plan, _, _, _, _, _, controls, _ = fixture()
        trace = CPU["generate"](
            SimpleNamespace(
                workload="affine-chase",
                seed=1,
                count=4,
                window_ns=100,
                spacing_ns=10,
                deadline_ns=10,
                table_elements=4097,
                chains=2,
                hops=3,
                mix_seed=None,
            )
        )
        controls["max_elements"] = 4097
        plan["cell"][1] = "affine-chase/warm/fits-llc"
        plan["geometry"]["offers_per_block"] = {
            kind: sum(row["kind"] == kind for row in trace["offers"])
            for kind in ("affine", "ves", "background")
        }
        payload = 8 * 4097 + 8 * 2 * 4 + 4 * 4096 * 4
        plan["geometry"]["memory_bytes"] = payload
        plan["geometry"]["scratch_bytes"] = 200000
        block = {"trace": trace}
        cpu_arm._project(plan, block, CPU, controls)
        plan["geometry"]["memory_bytes"] = payload - 1
        with self.assertRaisesRegex(ValueError, "managed payload"):
            cpu_arm._project(plan, block, CPU, controls)
        plan["geometry"]["memory_bytes"] = payload
        plan["cell"][1] = "affine-chase/cold/fits-llc"
        with self.assertRaisesRegex(ValueError, "differs from cell"):
            cpu_arm._project(plan, block, CPU, controls)
        plan["cell"][1] = "affine-chase/warm/fits-llc"
        block["trace"] = fixture()[0]["slots"][0]["blocks"][0]["trace"]
        with self.assertRaisesRegex(ValueError, "differs from cell"):
            cpu_arm._project(plan, block, CPU, controls)

    def test_same_slot_repeat_with_distinct_captures(self):
        values = list(fixture())
        values[0]["geometry"]["blocks"] = 2
        values[1].update(
            blocks=12,
            offers=48,
            duration_ns=20000,
            file_bytes=1200000,
            record_bytes=1200000,
        )
        for index, slot in enumerate(values[0]["slots"]):
            slot["blocks"].append(copy.deepcopy(slot["blocks"][0]))
            values[2][index]["blocks"].append(values[2][index]["blocks"][0])
            for arm in cpu_arm.ARMS:
                raw = json.dumps(
                    dict(
                        topology=dict(llc=dict(line_bytes=64)),
                        tag=[index, arm, "second"],
                    )
                ).encode()
                values[4][index]["arms"][arm].append(raw)
                values[3][index]["arms"][arm].append(digest(raw))
        with patch.object(cpu_input, "inspect", return_value={"status": "captured"}):
            result = assemble(values)
        self.assertEqual(len(result["slots"][0]["arms"]["fixed"]), 2)

    def test_preflight_fails_before_capture_decoding(self):
        def duplicate_work(values):
            plan = values[0]
            plan["slots"][1]["blocks"][0] = copy.deepcopy(plan["slots"][0]["blocks"][0])

        def relabeled_same_work(values):
            plan = values[0]
            original = plan["slots"][0]["blocks"][0]["trace"]
            clone = copy.deepcopy(original)
            clone["seed"] = 2
            original["seed"] = 1
            original["table_elements"] = clone["table_elements"] = 2
            left = CPU["cycle_table"](2, 1, 64)[0]
            right = CPU["cycle_table"](2, 2, 64)[0]
            for source, target in zip(original["offers"], clone["offers"], strict=True):
                source["positions"] = [x % 2 for x in source["positions"]]
                target["positions"] = [
                    right.index(left[x]) for x in source["positions"]
                ]
            plan["slots"][1]["blocks"][0]["trace"] = clone

        changes = (
            duplicate_work,
            lambda v: v[0]["slots"][0]["blocks"][0]["trace"].update(hops=1),
            relabeled_same_work,
            lambda v: v[2].reverse(),
            lambda v: v[4][1]["arms"].update(fixed=v[4][0]["arms"]["fixed"]),
            lambda v: v[0]["geometry"].update(offers_per_block={"ves": 3}),
            lambda v: v[0]["geometry"].update(measurement_ns=99),
            lambda v: v[0]["geometry"].update(placement=[0, 2]),
            lambda v: v[6].update(line_bytes=3),
            lambda v: v[7].update(candidate=dict(v[7]["fixed"])),
            lambda v: v[7].update(
                fixed=dict(mode="fixed", prefetch="next"),
                candidate=dict(mode="fixed", prefetch="demand"),
            ),
            lambda v: v[7].update(candidate=dict(mode="observe", prefetch="demand")),
        )
        for change in changes:
            values = list(fixture())
            change(values)
            with self.subTest(change=change), patch.object(
                Blocks, "read_json", side_effect=AssertionError("decoded")
            ):
                with self.assertRaises(ValueError):
                    assemble(values)
        values = list(fixture())
        values[5] = 1
        with patch.object(Blocks, "read_json", side_effect=AssertionError("decoded")):
            with self.assertRaises(ValueError):
                assemble(values)


if __name__ == "__main__":
    unittest.main()
