import errno
from copy import deepcopy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).with_name("io-workloads")))
from replay import generate, native_delays, reconcile, validate_ledger


class IoWorkloadTests(unittest.TestCase):
    def test_schedule_is_absolute_and_can_offer_a_burst(self):
        trace = generate("file", seed=29, count=3, spacing_ns=0)
        self.assertEqual(trace, generate("file", seed=29, count=3, spacing_ns=0))
        self.assertEqual([offer["offer_ns"] for offer in trace["offers"]], [0] * 3)
        validate_ledger(trace)
        trace["offers"][1]["id"] = 0
        with self.assertRaises(ValueError):
            validate_ledger(trace)

    def test_reconciles_cutoff_without_counting_a_send_as_delivery(self):
        trace = generate("tcp", count=5, spacing_ns=0, window_ns=100, deadline_ns=70)
        rows = [
            {"id": 0, "attempt_ns": 10, "accept_ns": 20, "delivery_ns": 30},
            {"id": 1, "attempt_ns": 10, "accept_ns": 20, "delivery_ns": 110},
            {"id": 2, "attempt_ns": 10, "reject_ns": 30},
            {"id": 3, "attempt_ns": 10, "accept_ns": 20, "failed_ns": 30},
            {"id": 4},
        ]
        result = reconcile(trace, rows)
        self.assertEqual(result["offered"], 5)
        self.assertEqual(result["completed"], 1)
        self.assertEqual(result["unfinished"], 1)
        self.assertEqual(result["failed"], 1)
        self.assertEqual(result["rejected"], 1)
        self.assertEqual(result["never_submitted"], 1)
        self.assertEqual(result["oldest_unfinished_age_ns"], 100)

    def test_rejects_missing_duplicate_or_impossible_rows(self):
        trace = generate("file", count=2, spacing_ns=0)
        with self.assertRaises(ValueError):
            reconcile(trace, [{"id": 0}])
        with self.assertRaises(ValueError):
            reconcile(trace, [{"id": 0}, {"id": 0}])
        with self.assertRaises(ValueError):
            reconcile(trace, [{"id": 0, "delivery_ns": 100}, {"id": 1}])
        with self.assertRaises(ValueError):
            reconcile(
                trace,
                [
                    {"id": 0, "attempt_ns": 10, "accept_ns": 20, "delivery_ns": 15},
                    {"id": 1},
                ],
            )

    def test_tcp_receive_can_precede_the_observed_send_return(self):
        trace = generate("tcp", count=1)
        result = reconcile(
            trace, [{"id": 0, "attempt_ns": 10, "accept_ns": 30, "delivery_ns": 20}]
        )
        self.assertEqual(result["completed"], 1)

    def test_native_boundaries_join_by_request_not_by_array_order(self):
        events = [
            {
                "stage": "read",
                "event": event,
                "logical_request": 5,
                "native_request": request,
                "ns": time,
            }
            for event, request, time in [
                ("native_result", 10, 30),
                ("native_committed", 11, 40),
                ("native_committed", 10, 20),
                ("native_result", 11, 60),
            ]
        ]
        self.assertEqual(sorted(native_delays(events, "read", 10, 70)), [10, 20])
        with self.assertRaises(ValueError):
            list(native_delays(events + events[:1], "read", 10, 70))
        with self.assertRaises(ValueError):
            list(native_delays(events[1:], "read", 10, 70))


class NativeCaptureCliTests(unittest.TestCase):
    def replay_capture(self, trace, capture):
        cli = Path(__file__).with_name("io-workloads") / "replay.py"
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            ledger = directory / "ledger.json"
            ledger.write_text(json.dumps(trace))
            binary = directory / "fixture"
            binary.write_text(
                f"#!/usr/bin/env python3\nprint({json.dumps(capture)!r})\n"
            )
            binary.chmod(0o700)
            return subprocess.run(
                [
                    sys.executable,
                    "-B",
                    cli,
                    "replay",
                    ledger,
                    binary,
                    capture["arm"],
                    "--cpu",
                    "4",
                ],
                capture_output=True,
                text=True,
                timeout=5,
            )

    def tcp_fixture(self):
        trace = generate("tcp", count=3, spacing_ns=0, window_ns=100, deadline_ns=70)
        capture = {
            "workload": "tcp",
            "arm": "multishot",
            "cpu": 4,
            "requested_backend": "multishot",
            "actual_backend": "one-shot",
            "fallback": True,
            "frame_bytes": 257,
            "verified_frames": 2,
            "received_bytes": 514,
            "wire_offer_capacity_bytes": 771,
            "producer_socket_send_buffer_bytes": 131072,
            "provider_buffer_entries": 8,
            "provider_buffer_entry_bytes": 4096,
            "peak_application_chunk_leases": 2,
            "half_close_start_ns": 124,
            "half_close_return_ns": 130,
            "eof_ns": 126,
            "producer_close_ns": 135,
            "sticky_eof_ns": 136,
            "stream_close_start_ns": 137,
            "stream_close_callback_ns": 138,
            "context_retired_ns": 140,
            "offers": [
                {
                    "id": 0,
                    "attempt_ns": 10,
                    "send_start_ns": 11,
                    "accept_ns": 95,
                    "delivery_ns": 115,
                    "confirmed_bytes": 257,
                    "error": 0,
                },
                {
                    "id": 1,
                    "attempt_ns": 98,
                    "send_start_ns": 121,
                    "accept_ns": 124,
                    "delivery_ns": 123,
                    "confirmed_bytes": 257,
                    "error": 0,
                },
                {"id": 2, "confirmed_bytes": 0, "error": 0},
            ],
            "chunks": [
                {
                    "id": 0,
                    "next_start_ns": -5,
                    "delivered_ns": 50,
                    "bytes": 100,
                    "lease_return_ns": 150,
                },
                {
                    "id": 1,
                    "next_start_ns": 60,
                    "delivered_ns": 114,
                    "bytes": 157,
                    "lease_return_ns": 116,
                },
                {
                    "id": 2,
                    "next_start_ns": 117,
                    "delivered_ns": 122,
                    "bytes": 257,
                    "lease_return_ns": 124,
                },
            ],
        }
        return trace, capture

    def test_accepts_real_fallback_fragmentation_and_late_drain(self):
        trace, capture = self.tcp_fixture()
        # Receiver can process the second frame before the send syscall returns.
        completed = self.replay_capture(trace, capture)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(json.loads(completed.stdout)["summary"]["unfinished"], 2)

    def test_accepts_no_effect_send_rejection_and_late_lease_return(self):
        trace, capture = self.tcp_fixture()
        capture["offers"][1] = {
            "id": 1,
            "attempt_ns": 98,
            "send_start_ns": 121,
            "reject_ns": 124,
            "confirmed_bytes": 0,
            "error": errno.EAGAIN,
        }
        capture["chunks"].pop()
        capture["chunks"][0]["lease_return_ns"] = 2_000_000_101
        capture.update(received_bytes=257, verified_frames=1)
        completed = self.replay_capture(trace, capture)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(json.loads(completed.stdout)["verified_frames"], 1)

    def test_rejects_contradictory_tcp_receipts(self):
        trace, original = self.tcp_fixture()
        mutations = {
            "fallback flag": lambda r: r.update(fallback=False),
            "requested profile": lambda r: r.update(requested_backend="one-shot"),
            "unknown actual backend": lambda r: r.update(actual_backend="incremental"),
            "missing chunks": lambda r: r.update(chunks=[]),
            "receive total": lambda r: r.update(received_bytes=0),
            "frame total": lambda r: r.update(verified_frames=3),
            "declared wire cap": lambda r: r.update(wire_offer_capacity_bytes=1000),
            "chunk size": lambda r: r["chunks"][0].update(bytes=4097),
            "chunk ID type": lambda r: r["chunks"][0].update(id=False),
            "declared buffer geometry": lambda r: r.update(
                provider_buffer_entry_bytes=4097
            ),
            "confirmed bytes": lambda r: r["offers"][0].update(confirmed_bytes=256),
            "lease cap": lambda r: r.update(peak_application_chunk_leases=3),
            "lease undercount": lambda r: r.update(peak_application_chunk_leases=1),
            "early first return": lambda r: r["chunks"][0].update(lease_return_ns=139),
            "overlapping next": lambda r: r["chunks"][2].update(next_start_ns=115),
            "completion before finishing chunk": lambda r: r["offers"][0].update(
                delivery_ns=113
            ),
            "terminal outside drain": lambda r: r["offers"][0].update(
                delivery_ns=2_000_000_101
            ),
            "attempt at cutoff": lambda r: r["offers"][1].update(attempt_ns=100),
            "peer closed before EOF": lambda r: r.update(producer_close_ns=125),
        }
        for label, mutate in mutations.items():
            with self.subTest(label=label):
                capture = deepcopy(original)
                mutate(capture)
                run = self.replay_capture(trace, capture)
                self.assertEqual(run.returncode, 2, run.stdout)
                self.assertFalse(run.stdout)
                self.assertIn("error:", run.stderr)

    def test_rejects_file_capacity_and_drain_contradictions(self):
        trace = generate("file", count=1, window_ns=100)
        original = {
            "workload": "file",
            "arm": "fixed",
            "cpu": 4,
            "backend": "managed-buffered-file-avx2",
            "runtime_backing_bytes": 4096,
            "scratch_file_bytes": 8192,
            "max_fixture_descriptors": 4,
            "max_active_flows": 1,
            "arena_capacity_bytes": 8192,
            "peak_retained_bytes": 0,
            "verified_writes": 0,
            "trace_losses": 0,
            "runtime_counts": {
                "offered": 0,
                "accepted": 0,
                "rejected": 0,
                "delivered": 0,
            },
            "offers": [{"id": 0, "confirmed_bytes": 0, "error": 0}],
            "file_stages": [
                {
                    "id": 0,
                    "readback_verified": True,
                    "confirmed_read_bytes": 0,
                    "readback_ns": 125,
                }
            ],
            "runtime_trace": [],
            "shutdown_ns": 110,
            "joined_ns": 115,
            "reclaimed_ns": 120,
        }
        self.assertEqual(self.replay_capture(trace, original).returncode, 0)
        mutations = {
            "retained cap": lambda r: r.update(peak_retained_bytes=8193),
            "fabricated retention": lambda r: r.update(peak_retained_bytes=8192),
            "arena geometry": lambda r: r.update(arena_capacity_bytes=9000),
            "runtime counts": lambda r: r["runtime_counts"].update(offered=1),
            "lease without operation": lambda r: r["file_stages"][0].update(
                output_return_ns=115
            ),
            "join before shutdown": lambda r: r.update(joined_ns=109),
            "readback before reclaim": lambda r: r["file_stages"][0].update(
                readback_ns=119
            ),
        }
        for label, mutate in mutations.items():
            with self.subTest(label=label):
                capture = deepcopy(original)
                mutate(capture)
                run = self.replay_capture(trace, capture)
                self.assertEqual(run.returncode, 2, run.stdout)
                self.assertFalse(run.stdout)
