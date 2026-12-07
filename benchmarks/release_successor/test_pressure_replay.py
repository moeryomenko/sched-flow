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
    return pressure_replay.bind(
        trace,
        controls,
        data,
        hashlib.sha256(data).hexdigest(),
        pressure=runpy.run_path(str(PRESSURE)),
        native_blocks=NOOP_BLOCKS,
        native_policy=NOOP_POLICY,
    )


class PressureReplayTests(unittest.TestCase):
    def test_witness_binding_rejects_altered_input(self):
        controls = dict(load="nominal", cutoff_ns=54000000, no_observers=False)
        trace = memory_input.make_input(**controls, rank=40320)
        capture = {
            "workload": "memory",
            "input_witness": pressure_replay._expected_witness(
                memory_input.wire(trace)
            ),
            "events": [dict(id=i, status="unsubmitted") for i in range(18)],
            "samples": [dict(retained_bytes=0, reserved_bytes=0)],
            "peak_charge_bytes": 0,
            "peak_retained_bytes": 0,
            "retention_cap_bytes": 1,
            "capacity_rejections": 0,
        }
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
            pressure_replay.bind(
                trace,
                controls,
                encode(capture),
                "0" * 64,
                pressure={},
                native_blocks=NOOP_BLOCKS,
                native_policy=NOOP_POLICY,
            )
        duplicate = b'{"workload":"memory","workload":"memory"}'
        with self.assertRaisesRegex(ValueError, "duplicate"):
            pressure_replay.bind(
                trace,
                controls,
                duplicate,
                hashlib.sha256(duplicate).hexdigest(),
                pressure={},
                native_blocks=NOOP_BLOCKS,
                native_policy=NOOP_POLICY,
            )

    def test_shutdown_witness_and_reconciliation(self):
        controls = dict(
            load="nominal", cutoff_ns=72000000, seal_coordinate=7, timeout_control=False
        )
        trace = shutdown_input.make_input(**controls, rank=1)
        capture = {
            "workload": "shutdown",
            "input_witness": pressure_replay._expected_witness(
                shutdown_input.wire(trace)
            ),
            "events": [dict(id=i, status="unsubmitted") for i in range(24)],
            "quiescent_ns": 1,
            "joined_ns": 2,
            "reclaimed_ns": 3,
            "reclamation": {"bytes_after_reclaim": 0},
        }
        self.assertEqual(bind(trace, controls, capture)["unsubmitted"], 24)
        capture["input_witness"]["seal_ns"] += 1
        with self.assertRaises(ValueError):
            bind(trace, controls, capture)

    def test_shutdown_cpu_witness_recomputes_and_rejects_bad_endpoints(self):
        controls = dict(
            load="nominal", cutoff_ns=72000000, seal_coordinate=7, timeout_control=False
        )
        trace = shutdown_input.make_input(**controls, rank=1)
        witness = dict(
            format="shutdown-rusage-self-v1",
            quantum_ns=1000,
            before_user_us=2,
            before_system_us=3,
            after_user_us=7,
            after_system_us=5,
        )
        capture = {
            "workload": "shutdown",
            "input_witness": pressure_replay._expected_witness(
                shutdown_input.wire(trace)
            ),
            "run_cpu_witness": witness,
            "events": [dict(id=i, status="unsubmitted") for i in range(24)],
            "quiescent_ns": 1,
            "joined_ns": 2,
            "reclaimed_ns": 3,
            "reclamation": {"bytes_after_reclaim": 0},
        }
        self.assertEqual(bind(trace, controls, capture)["run_cpu_ns"], 7000)
        for change in (
            lambda w: w.update(after_user_us=1),
            lambda w: w.update(after_system_us=True),
            lambda w: w.update(quantum_ns=1),
            lambda w: w.update(extra=0),
        ):
            broken = copy.deepcopy(capture)
            change(broken["run_cpu_witness"])
            with self.assertRaises(ValueError):
                bind(trace, controls, broken)

    def test_contrast_binds_arm_to_frozen_policy(self):
        cases = (
            (
                memory_input,
                dict(load="nominal", cutoff_ns=54000000, no_observers=False),
                "memory",
                "discard-on-return",
                "keep-pages",
            ),
            (
                shutdown_input,
                dict(
                    load="nominal",
                    cutoff_ns=72000000,
                    seal_coordinate=7,
                    timeout_control=False,
                ),
                "shutdown",
                "park-quiescence",
                "poll-quiescence",
            ),
        )
        for adapter, controls, workload, fixed, candidate in cases:
            trace = adapter.make_input(**controls, rank=1)
            capture = {
                "workload": workload,
                "input_witness": pressure_replay._expected_witness(adapter.wire(trace)),
                "cpu": 2,
                "events": [
                    dict(id=i, status="unsubmitted")
                    for i in range(len(trace["offers"]))
                ],
            }
            if workload == "memory":
                capture.update(mapping_cap_bytes=4096, retention_cap_bytes=4096)
            else:
                capture.update(
                    runtime_threads=3,
                    runtime_backing_bytes=4096,
                    caller_affinity=[2],
                    reclamation={"bytes_after_join": 4096},
                    held_callback_returned_ns=None,
                )
            policy_controls = dict(
                policy_evidence_version=1, cpu=2, caller_affinity=[2]
            )
            policy = dict(
                inspect_policy=native_policy.inspect_policy,
                shutdown_chronology=lambda *args: None,
            )
            for arm, setting in (("fixed", fixed), ("candidate", candidate)):
                capture["policy"] = dict(
                    setting=setting,
                    discarded_units=0,
                    blocking_waits=0,
                    polling_attempts=0,
                )
                data = encode(capture)

                def audit(requested):
                    return pressure_replay.bind(
                        trace,
                        controls,
                        data,
                        hashlib.sha256(data).hexdigest(),
                        pressure={"reconcile": lambda *args: {}},
                        native_blocks=NOOP_BLOCKS,
                        native_policy=policy,
                        contrast=dict(
                            version=1, arm=requested, controls=policy_controls
                        ),
                    )

                result = audit(arm)["policy_contrast"]
                self.assertEqual(result["arm"], arm)
                self.assertFalse(result["exercised"])
                with self.assertRaises(ValueError):
                    audit("candidate" if arm == "fixed" else "fixed")

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary"
    )
    def test_native_contrast_rejects_relabeling(self):
        cpu = min(os.sched_getaffinity(0))
        cases = (
            (
                memory_input,
                dict(load="nominal", cutoff_ns=54000000, no_observers=False),
                "keep-pages",
            ),
            (
                shutdown_input,
                dict(
                    load="nominal",
                    cutoff_ns=72000000,
                    seal_coordinate=7,
                    timeout_control=False,
                ),
                "poll-quiescence",
            ),
        )
        for adapter, controls, alternate in cases:
            trace = adapter.make_input(**controls, rank=1)
            for arm, args in (("fixed", []), ("candidate", [alternate])):
                result = subprocess.run(
                    [os.environ["SCHED_FLOW_PRESSURE_BINARY"], str(cpu), *args],
                    input=adapter.wire(trace).encode(),
                    capture_output=True,
                    timeout=12,
                    check=True,
                )
                data = result.stdout
                raw = json.loads(data)
                policy_controls = dict(
                    policy_evidence_version=1,
                    cpu=cpu,
                    caller_affinity=raw.get("caller_affinity"),
                )

                def audit(requested):
                    return pressure_replay.bind(
                        trace,
                        controls,
                        data,
                        hashlib.sha256(data).hexdigest(),
                        pressure=runpy.run_path(str(PRESSURE)),
                        native_blocks=native_blocks,
                        native_policy=native_policy,
                        contrast=dict(
                            version=1, arm=requested, controls=policy_controls
                        ),
                    )

                self.assertEqual(audit(arm)["policy_contrast"]["arm"], arm)
                with self.assertRaises(ValueError):
                    audit("candidate" if arm == "fixed" else "fixed")

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary"
    )
    def test_actual_memory_raw_capture(self):
        controls = dict(load="nominal", cutoff_ns=54000000, no_observers=False)
        trace = memory_input.make_input(**controls, rank=40320)
        result = subprocess.run(
            [
                os.environ["SCHED_FLOW_PRESSURE_BINARY"],
                str(min(os.sched_getaffinity(0))),
            ],
            input=memory_input.wire(trace).encode(),
            capture_output=True,
            timeout=12,
            check=True,
        )
        summary = pressure_replay.bind(
            trace,
            controls,
            result.stdout,
            hashlib.sha256(result.stdout).hexdigest(),
            pressure=runpy.run_path(str(PRESSURE)),
            native_blocks=native_blocks,
            native_policy=native_policy,
        )
        self.assertEqual(summary["offered"], 18)
        capture = json.loads(result.stdout)
        for mutate in (
            lambda c: c.update(retention_cap_bytes=1),
            lambda c: c["samples"][-1].update(mapped_bytes=1),
        ):
            broken = copy.deepcopy(capture)
            mutate(broken)
            data = encode(broken)
            with self.assertRaises(ValueError):
                pressure_replay.bind(
                    trace,
                    controls,
                    data,
                    hashlib.sha256(data).hexdigest(),
                    pressure=runpy.run_path(str(PRESSURE)),
                    native_blocks=native_blocks,
                    native_policy=native_policy,
                )

    @unittest.skipUnless(
        os.environ.get("SCHED_FLOW_PRESSURE_BINARY"), "requires local pressure binary"
    )
    def test_actual_shutdown_raw_capture(self):
        controls = dict(
            load="nominal", cutoff_ns=72000000, seal_coordinate=7, timeout_control=False
        )
        trace = shutdown_input.make_input(**controls, rank=1)
        result = subprocess.run(
            [
                os.environ["SCHED_FLOW_PRESSURE_BINARY"],
                str(min(os.sched_getaffinity(0))),
            ],
            input=shutdown_input.wire(trace).encode(),
            capture_output=True,
            timeout=12,
            check=True,
        )

        def audit(data):
            return pressure_replay.bind(
                trace,
                controls,
                data,
                hashlib.sha256(data).hexdigest(),
                pressure=runpy.run_path(str(PRESSURE)),
                native_blocks=native_blocks,
                native_policy=native_policy,
            )

        summary = audit(result.stdout)
        self.assertEqual(summary["offered"], 24)
        capture = json.loads(result.stdout)
        cpu = capture["run_cpu_witness"]
        expected = 1000 * (
            cpu["after_user_us"]
            - cpu["before_user_us"]
            + cpu["after_system_us"]
            - cpu["before_system_us"]
        )
        self.assertEqual(summary["run_cpu_ns"], expected)
        for mutate in (
            lambda c: c["reclamation"].update(bytes_after_reclaim=1),
            lambda c: c["events"][0].update(seal_phase="post"),
        ):
            broken = copy.deepcopy(capture)
            mutate(broken)
            with self.assertRaises(ValueError):
                audit(encode(broken))


if __name__ == "__main__":
    unittest.main()
