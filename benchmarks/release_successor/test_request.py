import copy
import unittest
import request


def data(value):
    return request.canonical(value)


def fixture(repeat=False):
    block = "a" * 64
    blocks = [block, block] if repeat else [block]
    desc = {
        "order": "fixed-first",
        "effective_work_sha256": request.sha(
            b"".join(bytes.fromhex(x) for x in blocks)
        ),
    }
    slot = {
        "id": "slot",
        "order": "fixed-first",
        "ledger_sha256": request.sha(data(desc)),
        "arm_descriptor": desc,
    }
    plan = data({"format": "paired-score-plan-v1", "primary": [slot], "reserve": []})
    key = ("scan", "case", "load")
    cell = {
        "family": key[0],
        "case": key[1],
        "load": key[2],
        "score_plan_sha256": request.sha(plan),
    }
    revision, tree = "1" * 40, "2" * 40
    manifest = data(
        {
            "format": "release-calibration-manifest-v3",
            "candidate_revision": revision,
            "candidate_tree": tree,
            "cells": [cell],
        }
    )
    lab_conditions_bytes = b"conditions"
    conditions = data(
        {
            "format": "release-network-conditions-v1",
            "lab_conditions_sha256": request.sha(lab_conditions_bytes),
            "cells": [
                {"family": "scan", "case": "case", "load": "load", "network": "none"}
            ],
        }
    )
    reservation = data(
        {
            "format": "release-reservation-v3",
            "id": "reservation",
            "candidate_revision": revision,
            "candidate_tree": tree,
            "manifest_sha256": request.sha(manifest),
            "host_id": "host",
            "cgroup_id": "group",
            "cpus": [1, 2],
            "memory_max_bytes": 1,
            "memory_swap_max_bytes": 0,
            "scratch_max_bytes": 1,
            "network": "none",
            "not_before_ns": 1,
            "expires_ns": 10,
            "conditions_sha256": request.sha(conditions),
        }
    )
    attempt = {
        "family": "scan",
        "case": "case",
        "load": "load",
        "slot_id": "slot",
        "order": "fixed-first",
        "descriptor_sha256": slot["ledger_sha256"],
        "effective_block_sha256": blocks,
        "arms": ["fixed", "candidate"],
    }
    cohort = data(
        {
            "format": "release-cohort-v3",
            "phase": "calibration",
            "cohort_id": "cohort",
            "attempts": [attempt],
        }
    )
    index = data(
        [
            {
                "family": "scan",
                "case": "case",
                "load": "load",
                "sha256": request.sha(plan),
            }
        ]
    )
    req = data(
        {
            "format": "release-request-v3",
            "phase": "calibration",
            "store_id": "store",
            "manifest_sha256": request.sha(manifest),
            "build_receipt_sha256": "0" * 64,
            "reservation_sha256": request.sha(reservation),
            "cohort_commitment_sha256": request.sha(cohort),
            "score_plan_sha256": request.sha(index),
            "evidence_index_sha256": None,
            "attempts": [attempt],
        }
    )
    return dict(
        lab_conditions_bytes=lab_conditions_bytes,
        request_bytes=req,
        manifest_bytes=manifest,
        reservation_bytes=reservation,
        conditions_bytes=conditions,
        cohort_bytes=cohort,
        index_bytes=index,
        plans={key: plan},
        effective_blocks={key: {"slot": blocks}},
        pins={
            "request": request.sha(req),
            "manifest": request.sha(manifest),
            "reservation": request.sha(reservation),
            "conditions": request.sha(conditions),
            "lab_conditions": request.sha(lab_conditions_bytes),
            "build_receipt": "0" * 64,
            "store_id": "store",
            "phase": "calibration",
            "revision": revision,
            "tree": tree,
        },
        now_ns=5,
    )


class BindingTest(unittest.TestCase):
    def test_valid(self):
        request.validate(**fixture())

    def test_within_attempt_block_multiplicity(self):
        request.validate(**fixture(repeat=True))

    def test_independent_pins_and_time(self):
        for field in ("request", "manifest", "reservation", "conditions"):
            args = fixture()
            args["pins"][field] = "f" * 64
            with self.subTest(field=field), self.assertRaises(request.Invalid):
                request.validate(**args)
        for now in (0, 10):
            args = fixture()
            args["now_ns"] = now
            with self.assertRaises(request.Invalid):
                request.validate(**args)

    def test_lab_conditions_require_independent_bytes_and_pin(self):
        for field in ("lab_conditions_bytes",):
            args = fixture()
            args[field] += b" "
            with self.assertRaises(request.Invalid):
                request.validate(**args)
        args = fixture()
        args["pins"]["lab_conditions"] = "f" * 64
        with self.assertRaises(request.Invalid):
            request.validate(**args)

    def test_cohort_index_and_blocks(self):
        for field in ("cohort_bytes", "index_bytes"):
            args = fixture()
            args[field] += b" "
            with self.subTest(field=field), self.assertRaises(request.Invalid):
                request.validate(**args)
        args = fixture()
        args["effective_blocks"][("scan", "case", "load")]["slot"] = ["b" * 64]
        with self.assertRaises(request.Invalid):
            request.validate(**args)

    def test_request_arm_mismatch_even_with_matching_cohort(self):
        args = fixture()
        req = request.parse(args["request_bytes"])
        req["attempts"][0]["arms"].reverse()
        cohort = request.parse(args["cohort_bytes"])
        cohort["attempts"] = copy.deepcopy(req["attempts"])
        args["cohort_bytes"] = data(cohort)
        req["cohort_commitment_sha256"] = request.sha(args["cohort_bytes"])
        args["request_bytes"] = data(req)
        args["pins"]["request"] = request.sha(args["request_bytes"])
        with self.assertRaises(request.Invalid):
            request.validate(**args)

    def test_ordered_mixed_network_conditions(self):
        cells = [
            dict(family="scan", case="c", load="l"),
            dict(family="ordinary-tcp", case="c", load="l"),
        ]
        entries = [
            cells[0] | {"network": "none"},
            cells[1] | {"network": "private-netns-ipv4-loopback"},
        ]

        def conditions(rows):
            return data(
                dict(
                    format="release-network-conditions-v1",
                    lab_conditions_sha256=request.sha(b"conditions"),
                    cells=rows,
                )
            )

        request.validate_network_conditions(
            conditions(entries), cells, "private-netns-ipv4-loopback"
        )
        for rows in (
            entries[::-1],
            entries[:1],
            entries + entries[:1],
            [entries[0], entries[1] | {"network": "none"}],
            [entries[0] | {"network": "invalid"}, entries[1]],
        ):
            with self.subTest(rows=rows), self.assertRaises(request.Invalid):
                request.validate_network_conditions(
                    conditions(rows), cells, "private-netns-ipv4-loopback"
                )
        with self.assertRaises(request.Invalid):
            request.validate_network_conditions(conditions(entries), cells, "none")

    def test_duplicate_json_rejected(self):
        with self.assertRaises(request.Invalid):
            request.parse(b'{"a":1,"a":2}')


if __name__ == "__main__":
    unittest.main()
