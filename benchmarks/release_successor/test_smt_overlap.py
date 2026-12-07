import unittest
from smt_overlap import measured_overlap
from test_smt_block import fixture, replay


def task(cpu, cls, start, end, accepted, dispatched):
    return dict(
        type="task",
        core=0,
        entry_cpu=cpu,
        **{"class": cls},
        started_ns=start,
        ended_ns=end,
        accepted_ns=accepted,
        dispatched_ns=dispatched,
    )


def block(*tasks):
    return dict(
        format="successor-smt-block-v1",
        raw_sha256="0" * 64,
        measurement_window_ns=(0, 10),
        controls={"cores": [dict(primary=0, peer=8)]},
        offers=list(tasks),
    )


class OverlapTest(unittest.TestCase):
    def test_rejects_window_outside_raw_measurement(self):
        with self.assertRaisesRegex(ValueError, "outside"):
            measured_overlap(block(), 0, 11, {})

    def test_simultaneous_mixed_class_and_eligibility(self):
        b = block(
            task(0, "ts", 2, 9, 0, 1),
            task(8, "ves", 3, 8, 0, 1),
            task(0, "ves", 11, 12, 4, 7),
        )
        result = measured_overlap(b, 0, 10, {(0, "ves"): [(5, 10)]})
        self.assertEqual(result["cores"][0]["overlap_ns"], 2)
        self.assertEqual(
            result["cores"][0]["intervals"],
            [
                {
                    "start_ns": 5,
                    "end_ns": 7,
                    "primary_class": "ts",
                    "peer_class": "ves",
                    "queued_classes": ["ves"],
                }
            ],
        )

    def test_disjoint_or_ineligible_queue_does_not_count(self):
        b = block(
            task(0, "ts", 2, 9, 0, 1),
            task(8, "ves", 3, 8, 0, 1),
            task(0, "ts", 11, 12, 8, 10),
        )
        self.assertEqual(
            measured_overlap(b, 0, 10, {(0, "ts"): [(0, 10)]})["cores"][0][
                "overlap_ns"
            ],
            0,
        )
        b["offers"][2]["accepted_ns"] = 4
        b["offers"][2]["dispatched_ns"] = 7
        self.assertEqual(measured_overlap(b, 0, 10, {})["cores"][0]["overlap_ns"], 0)
        self.assertEqual(
            measured_overlap(b, 0, 10, {(0, "ves"): [(0, 10)]})["cores"][0][
                "overlap_ns"
            ],
            0,
        )

    def test_half_open_edges_and_window_clipping(self):
        b = block(
            task(0, "ts", 0, 5, 0, 1),
            task(8, "ts", 5, 10, 0, 1),
            task(0, "ves", 12, 13, 2, 8),
        )
        self.assertEqual(
            measured_overlap(b, 0, 10, {(0, "ves"): [(0, 10)]})["cores"][0][
                "overlap_ns"
            ],
            0,
        )
        b["offers"][0]["ended_ns"] = 9
        self.assertEqual(
            measured_overlap(b, 6, 7, {(0, "ves"): [(0, 10)]})["cores"][0][
                "overlap_ns"
            ],
            1,
        )
        self.assertEqual(
            measured_overlap(b, 0, 10, {(0, "ves"): [(8, 10)]})["cores"][0][
                "overlap_ns"
            ],
            0,
        )

    def test_consumes_verified_native_block(self):
        rows, controls = fixture()
        validated = replay(rows, controls)
        result = measured_overlap(
            validated, 19, 1_000_000_019, {(0, "ts"): [(19, 1_000_000_019)]}
        )
        self.assertEqual(result["raw_sha256"], validated["raw_sha256"])
        self.assertEqual(result["cores"][0]["overlap_ns"], 0)

    def test_bad_windows_fail_closed(self):
        b = block()
        for eligibility in (
            {(0, "ts"): [(4, 4)]},
            {(1, "ts"): [(1, 2)]},
            {(0, "unknown"): [(1, 2)]},
        ):
            with self.assertRaises(ValueError):
                measured_overlap(b, 0, 10, eligibility)
        with self.assertRaises(ValueError):
            measured_overlap(b, 10, 10, {})


if __name__ == "__main__":
    unittest.main()
