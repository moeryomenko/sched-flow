import copy
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import unittest

import memory_input
import pressure_replay
import shutdown_input


BENCH = Path(__file__).resolve().parents[1]
PRESSURE = BENCH / "pressure-workloads" / "workloads.py"
sys.path.insert(0, str(BENCH / "sample-workloads"))
import native_blocks
import native_policy

NOOP_BLOCKS = {"pressure_resources": lambda mode, capture: None}
NOOP_POLICY = {"shutdown_chronology": lambda trace, capture: None}


def encode(value):
    return json.dumps(value, separators=(",", ":")).encode()


def bind(trace, controls, capture):
    data = encode(capture)
    return pressure_replay.bind(trace, controls, data, hashlib.sha256(data).hexdigest(),
                                pressure=runpy.run_path(str(PRESSURE)),
                                native_blocks=NOOP_BLOCKS, native_policy=NOOP_POLICY)


class PressureReplayTests(unittest.TestCase):
    def test_witness_binding_rejects_altered_input(self):
        controls = dict(load="nominal", cutoff_ns=54000000, no_observers=False)
        trace = memory_input.make_input(**controls, rank=40320)
        capture = {"workload": "memory", "input_witness": pressure_replay._expected_witness(memory_input.wire(trace)),
                   "events": [dict(id=i, status="unsubmitted") for i in range(18)],
                   "samples": [dict(retained_bytes=0, reserved_bytes=0)],
                   "peak_charge_bytes": 0, "peak_retained_bytes": 0, "retention_cap_bytes": 1,
                   "capacity_rejections": 0}
        self.assertEqual(bind(trace, controls, capture)["unsubmitted"], 18)
        for mutate in (
            lambda c: c["input_witness"]["rows"][2].update(offer_ns=1),
            lambda c: c["input_witness"]["rows"][2].update(argument=1),
            lambda c: c["input_witness"].update(no_observers=True),
            lambda c: c.pop("input_witness"),
        ):
            broken = copy.deepcopy(capture)
            mutate(broken)
            with self.assertRaises(ValueError):
                bind(trace, controls, broken)
        with self.assertRaisesRegex(ValueError, "digest"):
            pressure_replay.bind(trace, controls, encode(capture), "0" * 64, pressure={}, native_blocks=NOOP_BLOCKS, native_policy=NOOP_POLICY)
        duplicate = b'{"workload":"memory","workload":"memory"}'
        with self.assertRaisesRegex(ValueError, "duplicate"):
            pressure_replay.bind(trace, controls, duplicate, hashlib.sha256(duplicate).hexdigest(), pressure={}, native_blocks=NOOP_BLOCKS, native_policy=NOOP_POLICY)

    def test_shutdown_witness_and_reconciliation(self):
        controls = dict(load="nominal", cutoff_ns=72000000, seal_coordinate=7, timeout_control=False)
        trace = shutdown_input.make_input(**controls, rank=1)
        capture = {"workload": "shutdown", "input_witness": pressure_replay._expected_witness(shutdown_input.wire(trace)),
                   "events": [dict(id=i, status="unsubmitted") for i in range(24)],
                   "quiescent_ns": 1, "joined_ns": 2, "reclaimed_ns": 3,
                   "reclamation": {"bytes_after_reclaim": 0}}
        self.assertEqual(bind(trace, controls, capture)["unsubmitted"], 24)
        capture["input_witness"]["seal_ns"] += 1
        with self.assertRaises(ValueError):
            bind(trace, controls, capture)

    @unittest.skipUnless(os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary")
    def test_actual_memory_raw_capture(self):
        controls = dict(load="nominal", cutoff_ns=54000000, no_observers=False)
        trace = memory_input.make_input(**controls, rank=40320)
        result = subprocess.run([os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(min(os.sched_getaffinity(0)))],
                                input=memory_input.wire(trace).encode(), capture_output=True, timeout=12, check=True)
        summary = pressure_replay.bind(trace, controls, result.stdout, hashlib.sha256(result.stdout).hexdigest(),
                                       pressure=runpy.run_path(str(PRESSURE)),
                                       native_blocks=native_blocks, native_policy=native_policy)
        self.assertEqual(summary["offered"], 18)
        capture = json.loads(result.stdout)
        for mutate in (lambda c: c.update(retention_cap_bytes=1),
                       lambda c: c["samples"][-1].update(mapped_bytes=1)):
            broken = copy.deepcopy(capture)
            mutate(broken)
            data = encode(broken)
            with self.assertRaises(ValueError):
                pressure_replay.bind(trace, controls, data, hashlib.sha256(data).hexdigest(),
                                     pressure=runpy.run_path(str(PRESSURE)),
                                     native_blocks=native_blocks, native_policy=native_policy)

    @unittest.skipUnless(os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary")
    def test_actual_shutdown_raw_capture(self):
        controls = dict(load="nominal", cutoff_ns=72000000, seal_coordinate=7, timeout_control=False)
        trace = shutdown_input.make_input(**controls, rank=1)
        result = subprocess.run([os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(min(os.sched_getaffinity(0)))],
                                input=shutdown_input.wire(trace).encode(), capture_output=True, timeout=12, check=True)
        def audit(data):
            return pressure_replay.bind(trace, controls, data, hashlib.sha256(data).hexdigest(),
                                        pressure=runpy.run_path(str(PRESSURE)),
                                        native_blocks=native_blocks, native_policy=native_policy)
        self.assertEqual(audit(result.stdout)["offered"], 24)
        capture = json.loads(result.stdout)
        for mutate in (lambda c: c["reclamation"].update(bytes_after_reclaim=1),
                       lambda c: c["events"][0].update(seal_phase="post")):
            broken = copy.deepcopy(capture)
            mutate(broken)
            with self.assertRaises(ValueError):
                audit(encode(broken))


if __name__ == "__main__":
    unittest.main()
