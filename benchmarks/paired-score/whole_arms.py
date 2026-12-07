"""Adapt complete audited block streams to one observation per arm and class."""

import hashlib
import re
import sys
from array import array
from collections import Counter, defaultdict

from captures import (
    BENCHMARKS,
    COSTS,
    SECOND,
    TAIL_FLOORS,
    adapt,
    fraction,
    natural,
    require,
    resource_metrics,
    same,
)
from whole_arm_descriptor import FORMAT, LedgerSequence, commitment, synthetic_window

sys.path.insert(0, str(BENCHMARKS / "sample-workloads"))
from native_blocks import CPU_CASES, verified_rows
from sample_accounting import match_pair, records
from sample_design import (
    COUNTS,
    MAX_BLOCKS,
    MAX_RECORD_BYTES,
    block_seeds,
    cache_geometry,
)
from sample_design import geometry as sample_geometry

ADAPTERS = ("native-blocks", "synthetic-blocks")
ARMS = ("fixed", "candidate")
GEOMETRY_KEYS = {
    "fixture",
    "cache",
    "working_set",
    "target_llc_bytes",
    "elements",
    "blocks",
    "offers_per_block",
    "cutoff_ns",
}
DESCRIPTOR_KEYS = {
    "format",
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
    "ledger_sequence_sha256",
    "effective_work_sha256",
}
QUALITY = {"trace-loss", "unsubmitted-offer", "producer-lag-p99"}
RESOURCE_KEYS = (
    "cpu_ns",
    "peak_retained_bytes",
    "peak_charge_bytes",
    "incremental_peak_rss_bytes",
    "sampled_peak_retained_bytes",
    "sampled_incremental_rss_bytes",
    "process_lifetime_cpu_ns",
    "peak_process_rss_bytes",
    "mapping_exact_bytes",
    "resident_peak_sampled_bytes",
)


def expected_geometry(descriptor, classes):
    design = descriptor["geometry"]
    fixture = design["fixture"]
    if descriptor["adapter"] == "native-blocks":
        area = sample_geometry(
            fixture, descriptor["load"], design["cache"], design["working_set"]
        )
        expected_classes = area["populations"].keys() - {
            "quiescence",
            "native-cancel-ack",
        }
        require(
            set(classes) == expected_classes,
            "native plan must name every work population",
        )
        # A cache mode is a separate cell, not a way to change the policy arm.
        if fixture in (*CPU_CASES, "scan"):
            require(design["cache"] in ("cold", "warm"), "missing startup cache mode")
            cache_geometry(
                fixture,
                design["working_set"],
                design["target_llc_bytes"],
                design["elements"],
            )
            require(design["elements"] is not None, "missing native working-set extent")
        else:
            require(
                all(
                    design[name] is None
                    for name in ("cache", "working_set", "target_llc_bytes", "elements")
                ),
                "cache geometry does not apply to this fixture",
            )
        return area
    require(fixture == "synthetic", "synthetic-blocks needs synthetic geometry")
    require(
        all(
            design[name] is None
            for name in ("cache", "working_set", "target_llc_bytes", "elements")
        ),
        "cache geometry does not apply to synthetic blocks",
    )
    return {
        "fixture": fixture,
        "load": descriptor["load"],
        "cache": None,
        "working_set": None,
        "blocks_per_arm": design["blocks"],
        "offers_per_block": design["offers_per_block"],
        "cutoff_ns": design["cutoff_ns"],
        "max_record_bytes": MAX_RECORD_BYTES,
        "max_arm_wall_s": 14_400,
        "block_wall_timeout_s": 30,
        "populations": dict.fromkeys(classes, {}),
    }


def validate_descriptor(slot, plan):
    """Validate a frozen descriptor before opening any captures."""
    require(
        "unknown/work" not in plan["classes"],
        "unknown/work is reserved for unclassified shutdown offers",
    )
    descriptor = slot["arm_descriptor"]
    require(
        descriptor.keys() == DESCRIPTOR_KEYS and descriptor["format"] == FORMAT,
        "invalid whole-arm descriptor",
    )
    require(
        commitment(descriptor) == slot["ledger_sha256"],
        "whole-arm descriptor differs from the frozen commitment",
    )
    for key in ("adapter", "case", "load"):
        require(same(descriptor[key], plan[key]), f"whole arm uses a different {key}")
    require(
        same(descriptor["order"], slot["order"]),
        "whole arm uses a different slot order",
    )
    pair, master = descriptor["pair"], descriptor["master"]
    seed = next(block_seeds(master, pair, 1))
    require(
        slot["order"] == ("candidate-first" if pair % 2 else "fixed-first"),
        "wrong order for pair coordinate",
    )
    require(slot["seed"] == seed, "slot seed differs from the first block seed")
    require(
        same(descriptor["controls"], plan["settings"]),
        "whole arm uses different fixture controls",
    )
    design = descriptor["geometry"]
    require(design.keys() == GEOMETRY_KEYS, "invalid whole-arm geometry")
    area = expected_geometry(descriptor, plan["classes"])
    for actual, ceiling in (
        ("blocks", "blocks_per_arm"),
        ("offers_per_block", "offers_per_block"),
        ("cutoff_ns", "cutoff_ns"),
    ):
        require(
            0 < natural(design[actual], actual) <= area[ceiling],
            f"exceeds bounded {actual}",
        )
    native = plan["adapter"] == "native-blocks"
    if not native:
        synthetic_window(plan, expected=design["cutoff_ns"])
        require(
            design["blocks"] <= MAX_BLOCKS
            and design["offers_per_block"] <= 8192
            and design["blocks"] * design["offers_per_block"] <= 1_000_000
            and design["cutoff_ns"] <= 250_000_000,
            "synthetic whole arm exceeds the bounded design",
        )
    if native:
        require(design["fixture"] in COUNTS, "unknown native-block fixture")
        controls = descriptor["controls"]
        require(
            0 < natural(controls["deadline_ns"], "deadline_ns") <= 250_000_000,
            "native deadline is outside the planned bounds",
        )
        for key in ("cache", "working_set", "target_llc_bytes"):
            require(
                same(design[key], descriptor["controls"].get(key)),
                f"geometry and controls disagree on {key}",
            )
        build = descriptor["build"]
        require(
            build.keys() == {"revision", "tree", "manifest_sha256"},
            "missing exact build references",
        )
        for key in ("revision", "tree"):
            require(
                re.fullmatch(r"[a-f0-9]{40}|[a-f0-9]{64}", build[key]),
                f"invalid build {key}",
            )
        check_sha256(build["manifest_sha256"])
    else:
        require(
            descriptor["build"] is None, "synthetic blocks cannot name a native build"
        )
    arms = descriptor["arms"]
    require(arms.keys() == set(ARMS), "descriptor must name both arms")
    field = plan["contrast"]["field"]
    for arm in ARMS:
        data = arms[arm]
        require(
            data.keys() == {"binary_sha256", "requested", "effective"},
            "invalid arm design",
        )
        require(
            same(data["effective"][field], plan["contrast"][arm]),
            "descriptor contrast differs from plan",
        )
        if native:
            check_sha256(data["binary_sha256"])
        else:
            require(
                data["binary_sha256"] is None,
                "synthetic arm cannot pin a native binary",
            )
    require(
        same(
            {
                key: value
                for key, value in arms["fixed"]["effective"].items()
                if key != field
            },
            {
                key: value
                for key, value in arms["candidate"]["effective"].items()
                if key != field
            },
        ),
        "descriptor changes more than one effective mode",
    )
    require(
        arms["fixed"]["binary_sha256"] == arms["candidate"]["binary_sha256"],
        "policy arms must use the same binary",
    )
    check_sha256(descriptor["ledger_sequence_sha256"])
    check_sha256(descriptor["effective_work_sha256"])
    return descriptor


def check_sha256(value):
    require(
        isinstance(value, str) and re.fullmatch(r"[a-f0-9]{64}", value),
        "invalid SHA-256 pin",
    )


def applicable(fixture, scope, metric):
    """Applicability follows fixture semantics; the plan cannot waive a metric."""
    if fixture == "shutdown":
        if scope == "overlap/work":
            return False  # Outcome-dependent boundary straddlers are diagnostic.
        if scope == "sealed/work" and metric in (
            "p99",
            "goodput",
            "throughput",
            "progress",
        ):
            return False
    if fixture == "cancel" and scope in ("idle", "queued", "committed"):
        # A stopped target is not a useful I/O completion. Its distinct
        # stop-to-payload-return population remains required and observable.
        return metric not in ("deadline_failure", "goodput", "throughput")
    return True


class Distribution:
    """Pack bounded exact integer observations; never score an audit histogram."""

    def __init__(self):
        self.samples = array("q")

    def append(self, delta):
        self.samples.append(natural(delta, "observed delay"))

    def report(self):
        ordered = sorted(self.samples)
        count = len(ordered)
        return {
            "n": count,
            "max": ordered[-1] if count else None,
            "p50": ordered[(count + 1) // 2 - 1] if count else None,
            "p90": ordered[(9 * count + 9) // 10 - 1] if count else None,
            "p95": ordered[(95 * count + 99) // 100 - 1] if count else None,
            **{
                name: (
                    ordered[count - count // (floor // 100) - 1]
                    if count >= floor
                    else None
                )
                for name, floor in TAIL_FLOORS.items()
            },
        }


def native_observations(block):
    """Use only the native fields reconciled by the block audit."""
    fixture, raw, observed = block["fixture"], block["raw"], block["resources"]
    resources = {}
    retired = {}
    drain = outstanding = None
    losses = raw.get("lost_records")
    invariant = (
        {"audited_resource_limits": observed["resource_limits"]}
        if "resource_limits" in observed
        else {}
    )
    cutoff = block["ledger"].get("cutoff_ns", block["ledger"]["window_ns"])
    if fixture in (*CPU_CASES, "scan"):
        resources.update(
            cpu_ns=observed["pre_serialization_cpu_ns"],
            peak_process_rss_bytes=observed["peak_process_rss_bytes"],
        )
        if fixture in CPU_CASES:
            invariant.update(
                {key: raw[key] for key in ("topology", "threads", "controls")}
            )
            # Some controls are effective contrast dimensions in native adapters.
            invariant["controls"] = {
                key: value
                for key, value in invariant["controls"].items()
                if key not in block["effective"]
            }
        elif "llc" in raw:
            invariant["llc"] = raw["llc"]
    else:
        usage = raw["process_lifetime_usage"]
        resources.update(
            process_lifetime_cpu_ns=1000 * (usage["user_us"] + usage["system_us"]),
            peak_process_rss_bytes=usage["peak_rss_bytes"],
        )
    if fixture == "file":
        require(
            raw["binary_sha256"] == block["binary_sha256"]
            and raw["ledger_sha256"] == block["ledger_sha256"],
            "native FILE binary or ledger disagrees with block pin",
        )
        invariant.update(
            arena_capacity_bytes=raw["arena_capacity_bytes"], backend=raw["backend"]
        )
        losses = raw["trace_losses"]
        resources["sampled_peak_retained_bytes"] = raw["peak_retained_bytes"]
        drain, outstanding = max(0, raw["reclaimed_ns"] - cutoff), 0
        retired = {
            stage["id"]: stage.get(
                "output_return_ns", stage["descriptor_closed_observed_ns"]
            )
            for stage in raw["file_stages"]
            if stage.get("descriptor_closed_observed_ns") is not None
        }
    elif fixture == "tcp":
        require(
            raw["binary_sha256"] == block["binary_sha256"]
            and raw["ledger_sha256"] == block["ledger_sha256"],
            "native TCP binary or ledger disagrees with block pin",
        )
        invariant.update(socket_capacity_bytes=raw["producer_socket_send_buffer_bytes"])
        end = max(
            [
                raw["context_retired_ns"],
                *(chunk["lease_return_ns"] for chunk in raw["chunks"]),
            ]
        )
        drain, outstanding = max(0, end - cutoff), 0
    elif fixture == "memory":
        invariant.update(
            {
                key: raw[key]
                for key in ("unit_bytes", "mapping_cap_bytes", "retention_cap_bytes")
            }
        )
        resources.update(
            peak_retained_bytes=observed["retained_peak_exact_bytes"],
            peak_charge_bytes=raw["peak_charge_bytes"],
            sampled_incremental_rss_bytes=observed["rss_incremental_sampled_bytes"],
            mapping_exact_bytes=observed["mapping_exact_bytes"],
            resident_peak_sampled_bytes=observed["resident_peak_sampled_bytes"],
        )
    elif fixture == "cancel":
        resources["sampled_peak_retained_bytes"] = observed[
            "retained_at_stop_peak_sampled_bytes"
        ]
        retired = {row["id"]: row["payload_return"] for row in block["rows"]}
    elif fixture == "shutdown":
        resources["sampled_peak_retained_bytes"] = observed["retained_peak_exact_bytes"]
        if not raw["timed_out"]:
            drain = max(0, raw["reclaimed_ns"] - cutoff)
            # A quiescence time alone does not count all owners after drain.
    return resources, retired, drain, outstanding, losses, invariant


def synthetic_rows(stream, descriptor, arm):
    """Normalize synthetic raw lifecycle records through the existing validator."""
    design = descriptor["arms"][arm]
    cutoff = descriptor["geometry"]["cutoff_ns"]
    for block in records(stream):
        raw, ledger = block["raw"], block["ledger"]
        require(
            same(ledger["seed"], block["seed"]),
            "synthetic ledger seed differs from block",
        )
        capture = adapt("synthetic", ledger, block["ledger_sha256"], raw)
        require(
            capture.cutoff == cutoff, "synthetic window differs from whole-arm geometry"
        )
        synthetic_window(block, expected=cutoff)
        require(
            same(capture.matched_settings, descriptor["controls"]),
            "synthetic settings mismatch",
        )
        require(
            same(capture.effective_arm, design["effective"]),
            "synthetic effective arm mismatch",
        )
        status = "trace-loss" if capture.losses else "captured"
        require(
            block["status"] == status, "synthetic status contradicts raw observations"
        )
        rows = [
            {
                "id": index,
                "population": offer.kind,
                "submit": event.submit,
                "accept": event.accept,
                "terminal": event.terminal,
                "outcome": (
                    "unsubmitted"
                    if event.submit is None
                    else {"success": "completed", None: "pending"}.get(
                        event.outcome, event.outcome
                    )
                ),
            }
            for index, (offer, event) in enumerate(capture.rows)
        ]
        require(
            block.keys().isdisjoint(
                (
                    "control",
                    "requested",
                    "binary_sha256",
                    "rows",
                    "effective",
                    "resources",
                )
            ),
            "synthetic block contains conflicting derived fields",
        )
        block.update(
            rows=rows,
            control=descriptor["controls"] | {"cache": None, "working_set": None},
            requested=design["requested"],
            binary_sha256=None,
            effective=capture.effective_arm,
        )
        observations = (
            capture.resources,
            {index: event.retired for index, (_, event) in enumerate(capture.rows)},
            capture.drain_ns,
            capture.outstanding_after_drain,
            capture.losses,
            {},
        )
        yield block, observations


class ArmEvidence:
    """Collect bounded evidence without keeping decoded blocks in memory."""

    def __init__(self, path, source, descriptor, arm, area, plan):
        self.path, self.source, self.descriptor, self.arm = (
            path,
            source,
            descriptor,
            arm,
        )
        self.geometry, self.area, self.plan = descriptor["geometry"], area, plan
        self.sequence = LedgerSequence(self.geometry["fixture"])
        self.hasher = hashlib.sha256()
        self.block_counts = Counter()
        self.invalid_blocks = []
        self.file_bytes = 0
        self.block_index = 0
        self.complete = False
        self.observed_effective_work_sha256 = None
        self.started_ns = None
        self.finished_ns = None
        self.timing = defaultdict(lambda: defaultdict(Distribution))
        self.resource_counts = defaultdict(Counter)
        self.resources = defaultdict(Counter)
        self.deadlines_missing = Counter()
        self.retirement_missing = Counter()
        self.lags = defaultdict(Counter)
        self.cutoff_counts = defaultdict(Counter)
        self.hard = set()
        self.losses = Counter()
        self.drains = Counter()
        self.invariants = None
        self.unusable = set()

    def read_blocks(self, stream):
        """Bound actual stream bytes; hash the same bytes the audit parses."""
        for index in range(self.geometry["blocks"] + 1):
            line = stream.readline(self.area["max_record_bytes"] + 1)
            if not line:
                self.complete = True
                return
            self.file_bytes += len(line)
            self.hasher.update(line)
            require(
                len(line) <= self.area["max_record_bytes"],
                "sample record exceeds frozen bound",
            )
            require(
                index < self.geometry["blocks"],
                "extra sample block after frozen sequence",
            )
            yield line

    def __iter__(self):
        native = self.descriptor["adapter"] == "native-blocks"
        design = self.descriptor["arms"][self.arm]
        with self.path.open("rb") as stream:
            lines = iter(self.read_blocks(stream))

            class Reader:
                def readline(self, _limit):
                    return next(lines, b"")

            if native:
                audited = verified_rows(
                    self.geometry["fixture"],
                    Reader(),
                    self.area,
                    self.descriptor["master"],
                    self.descriptor["pair"],
                    self.geometry["target_llc_bytes"],
                )
                blocks = ((block, None) for block in audited)
            else:
                blocks = synthetic_rows(Reader(), self.descriptor, self.arm)
            for block, observations in blocks:
                self.block_index += 1
                wall_ns = block["finished_monotonic_ns"] - block["started_monotonic_ns"]
                require(
                    natural(block["started_monotonic_ns"], "block start")
                    < natural(block["finished_monotonic_ns"], "block end"),
                    "invalid block wall chronology",
                )
                if self.started_ns is None:
                    self.started_ns = block["started_monotonic_ns"]
                self.finished_ns = block["finished_monotonic_ns"]
                if wall_ns > self.area["block_wall_timeout_s"] * SECOND:
                    self.hard.add("block wall time exceeded the fixture budget")
                for key in ("binary_sha256", "requested"):
                    require(
                        same(block[key], design[key]),
                        f"{self.arm}: {key} differs from frozen arm",
                    )
                if native:
                    require(
                        same(block["control"], self.descriptor["controls"]),
                        "block controls differ from frozen fixture",
                    )
                if block.get("effective") is None:
                    self.unusable.add("effective arm evidence is incomplete")
                elif block["status"] != "backend-fallback":
                    require(
                        same(block["effective"], design["effective"]),
                        "effective arm differs from frozen mode",
                    )
                ledger = block["ledger"]
                require(
                    (
                        not native
                        or same(
                            ledger.get("cutoff_ns", ledger["window_ns"]),
                            self.geometry["cutoff_ns"],
                        )
                    )
                    and len(ledger["offers"]) == self.geometry["offers_per_block"]
                    and same(
                        ledger.get("buffer_elements", ledger.get("table_elements")),
                        self.geometry["elements"],
                    ),
                    "ledger extent differs from whole-arm geometry",
                )
                self.sequence.append(ledger)
                status = block["status"]
                self.block_counts[status] += 1
                if status != "captured":
                    self.invalid_blocks.append(
                        {
                            "block": block["block"],
                            "status": status,
                            "reason": block.get("reason"),
                        }
                    )
                if native and block["status"] not in ("invalid-block", "unsupported"):
                    observations = native_observations(block)
                if observations is not None:
                    self.observe(block, *observations)
                    if observations[4] and status != "trace-loss":
                        self.invalid_blocks.append(
                            {
                                "block": block["block"],
                                "status": "trace-loss",
                                "reason": "native loss counter is nonzero",
                            }
                        )
                if status == "partial-shutdown" or (
                    block["fixture"] == "shutdown"
                    and observations is not None
                    and block["raw"].get("timed_out") is True
                ):
                    self.hard.add("shutdown timed out before quiescence")
                yield block
        require(
            self.block_index == self.geometry["blocks"],
            "incomplete sample block stream",
        )
        ordered, effective = self.sequence.digests()
        self.observed_effective_work_sha256 = effective
        require(
            ordered == self.descriptor["ledger_sequence_sha256"],
            "whole-arm ledger sequence differs from the frozen descriptor",
        )
        require(
            effective == self.descriptor["effective_work_sha256"],
            "whole-arm effective work differs from the frozen descriptor",
        )
        require(
            self.hasher.hexdigest() == self.source["sha256"],
            "capture byte hash differs from receipt",
        )

    def observe(self, block, resources, retired, drain, outstanding, losses, invariant):
        if self.invariants is None:
            self.invariants = invariant
        require(
            same(self.invariants, invariant),
            "native invariant settings changed within an arm",
        )
        if losses is not None:
            self.losses["observed_blocks"] += 1
            self.losses["total"] += natural(losses, "lost records")
        for name, value in (("drain", drain), ("outstanding", outstanding)):
            if value is not None:
                self.drains[name] += 1
                self.drains[name + "_max"] = max(
                    self.drains[name + "_max"], natural(value, name)
                )
        if drain is not None and drain > self.plan["drain_budget_ns"]:
            self.hard.add("drain exceeded the fixture budget")
        if outstanding:
            self.hard.add("accepted obligations remained after drain")
        for scope, counters in [
            ("@run", resources),
            *resources.get("by_class", {}).items(),
        ]:
            for metric in RESOURCE_KEYS:
                value = counters.get(metric)
                if value is None:
                    continue
                natural(value, metric)
                self.resource_counts[scope][metric] += 1
                if metric in ("cpu_ns", "process_lifetime_cpu_ns"):
                    self.resources[scope][metric] += value
                else:
                    self.resources[scope][metric] = max(
                        self.resources[scope][metric], value
                    )
                if (
                    metric
                    in (
                        "peak_retained_bytes",
                        "peak_charge_bytes",
                        "sampled_peak_retained_bytes",
                    )
                    and value > self.plan["capacity_bytes"]
                ):
                    self.hard.add("capacity charge exceeded the fixture limit")
        self.observe_rows(block, retired)

    def observe_rows(self, block, retired):
        cutoff = self.geometry["cutoff_ns"]
        fixture = self.geometry["fixture"]
        for offer, row in zip(block["ledger"]["offers"], block["rows"], strict=True):
            arrival = offer["offer_ns"]
            kind = row["population"]
            if arrival >= cutoff:
                self.cutoff_counts[kind]["scheduled_after_cutoff"] += 1
                continue
            metrics = self.timing[kind]
            self.deadlines_missing[kind] += offer.get("deadline_ns") is None
            offered_at = row.get("arrival", row["submit"])
            if offered_at is not None:
                self.lags[kind]["observations"] += 1
                self.lags[kind]["above_250us"] += offered_at - arrival > 250_000
                metrics["producer_lag_ns"].append(offered_at - arrival)
            terminal = row["terminal"]
            if terminal is not None and terminal > cutoff:
                key = (
                    "late_rejection"
                    if row["outcome"] == "rejected"
                    else "late_accepted_terminal"
                )
                self.cutoff_counts[kind][key] += 1
            if terminal is not None and terminal <= cutoff:
                if row["outcome"] == "completed":
                    metrics["offer_to_completion_ns"].append(terminal - arrival)
                elif row["outcome"] == "rejected":
                    metrics["reject_response_ns"].append(terminal - arrival)
            if row["submit"] is None:
                metrics["unsubmitted_age_ns"].append(cutoff - arrival)
            accepted = row["accept"] is not None or (
                row["outcome"] not in ("rejected", "pending", "unsubmitted")
                and terminal is not None
            )
            accepted_at_cutoff = any(
                time is not None and time <= cutoff
                for time in (row["accept"], row.get("acceptance_upper_bound"))
            )
            if accepted_at_cutoff and (terminal is None or terminal > cutoff):
                metrics["unfinished_age_ns"].append(cutoff - arrival)
            if accepted and applicable(fixture, kind, "progress"):
                end = retired.get(offer["id"])
                if end is None:
                    self.retirement_missing[kind] += 1
                else:
                    metrics["offer_to_retirement_ns"].append(end - arrival)
                    limit = self.plan["progress_budget_ns"].get(kind)
                    if limit is not None and end - arrival > limit:
                        self.hard.add(
                            f"{kind}: offer-to-retirement age exceeded the progress bound"
                        )
            returned = row.get("payload_return")
            if returned is not None and returned <= cutoff:
                metrics["stop_to_payload_return_ns"].append(returned - row["stop"])
        if block.get("quiescence_ns") is not None:
            self.timing["@lifecycle"]["shutdown_to_quiescence_ns"].append(
                block["quiescence_ns"]
            )
        if fixture in (*CPU_CASES, "scan"):
            for row, event in zip(block["rows"], block["raw"]["events"], strict=True):
                timing = self.timing[row["population"]]
                start = event.get("start_ns")
                if start is not None and start <= cutoff:
                    accepted = event.get("accept_ns")
                    if accepted is not None:
                        timing["queue_ns"].append(start - accepted)
                    end = event.get("end_ns")
                    if end is not None and end <= cutoff:
                        timing["execution_elapsed_ns"].append(end - start)

    def report(self, audited):
        fixture = self.geometry["fixture"]
        count = self.geometry["blocks"]
        quality = set(audited["problems"]) & QUALITY
        if self.losses["total"]:
            quality.add("trace-loss")
        unusable = self.unusable | {
            key
            for key in audited["problems"]
            if key not in QUALITY and not key.startswith("insufficient-p99:")
        }
        if (
            fixture in (*CPU_CASES, "scan", "file", "tcp")
            and "producer-lag-p99" in quality
        ):
            # These paths use the same event for publication and attempt.
            unusable.discard("admission-lag-p99")
        for kind, lags in self.lags.items():
            if 100 * lags["above_250us"] > lags["observations"]:
                quality.add(f"{kind}: producer-lag-p99")
        unavailable = []
        if self.losses["observed_blocks"] != count:
            unavailable.append("trace loss count unavailable for one or more blocks")
            unusable.add("trace-loss gate unavailable")
        if self.drains["drain"] != count or self.drains["outstanding"] != count:
            unavailable.append(
                "bounded drain or exact end-of-drain obligations unavailable"
            )
        if self.resource_counts["@run"]["peak_charge_bytes"] != count:
            unavailable.append("exact peak capacity charge unavailable")
        populations = audited["classes"]
        metrics = {}
        scheduled = {kind: stats["offered"] for kind, stats in populations.items()}
        planned = self.plan["offers_per_class"]
        allowed = set(planned)
        if fixture == "shutdown":
            allowed.add("unknown/work")
        require(scheduled.keys() <= allowed, "unexpected classes in audited ledger")
        uncaptured = audited["uncaptured_offers"]
        unclassified = scheduled.get("unknown/work", 0)
        require(
            sum(scheduled.values()) + uncaptured == audited["scheduled_offers"],
            "audited class counts do not account for all scheduled offers",
        )
        require(
            audited["scheduled_offers"] == sum(planned.values()),
            "in-window ledger offer count differs from plan",
        )
        if fixture != "shutdown":
            require(
                all(
                    0 <= limit - scheduled.get(kind, 0) <= uncaptured
                    for kind, limit in planned.items()
                ),
                "in-window class offer counts differ from plan",
            )
        if unclassified:
            reason = "shutdown phase unavailable for some offers"
            unavailable.append(reason)
            unusable.add(reason)
        full_coverage = not (uncaptured or unclassified)
        resources = {
            scope: {
                name: (
                    self.resources[scope][name]
                    if self.resource_counts[scope][name] == count
                    else None
                )
                for name in RESOURCE_KEYS
            }
            for scope in ("@run", *self.plan["classes"])
        }
        distributions = {
            kind: {name: values.report() for name, values in by_metric.items()}
            for kind, by_metric in self.timing.items()
        }
        empty = Distribution().report()
        for kind in self.plan["classes"]:
            population = populations.setdefault(kind, {})
            by_metric = distributions.setdefault(kind, {})
            for name in (
                "producer_lag_ns",
                "offer_to_completion_ns",
                "reject_response_ns",
                "unfinished_age_ns",
                "unsubmitted_age_ns",
                "offer_to_retirement_ns",
            ):
                by_metric.setdefault(name, empty)
            offered = population.get("offered", 0)
            unfinished = population.get("unfinished", 0)
            completed = population.get("completed", 0)
            deadlines_known = offered > 0 and not self.deadlines_missing[kind]
            accepted_known = not population.get("cutoff_admission_unknown")
            on_time = population["on_time"] if deadlines_known else None
            population["exact_timing"] = by_metric
            population["offers_without_deadline"] = self.deadlines_missing[kind]
            population["cutoff_observations"] = dict(self.cutoff_counts[kind])
            if applicable(fixture, kind, "throughput") and not completed:
                unavailable.append(
                    f"{kind}: no observed useful completion before cutoff"
                )
            if not applicable(fixture, kind, "progress"):
                population["retirement_observation"] = "inapplicable"
            elif (
                not by_metric["offer_to_retirement_ns"]["n"]
                or self.retirement_missing[kind]
            ):
                population["retirement_observation"] = "missing"
                unavailable.append(
                    f"{kind}: complete retirement progress observation unavailable"
                )
            else:
                population["retirement_observation"] = "observed"
            oldest = (
                population.get("oldest_accepted_unfinished_ns") if unfinished else 0
            )
            tail = (
                "stop_to_payload_return_ns"
                if fixture == "cancel" and kind in ("idle", "queued", "committed")
                else "offer_to_completion_ns"
            )
            population["score_tail_population"] = tail
            tail_report = by_metric.setdefault(tail, empty)
            metrics[kind] = {
                "rejection": fraction(population.get("rejected", 0), offered),
                "deadline_failure": (
                    fraction(population["deadline_failures"], population["due"])
                    if deadlines_known
                    else None
                ),
                "unfinished": fraction(unfinished, offered) if accepted_known else None,
                "oldest_age_ns": oldest if offered and accepted_known else None,
                "throughput": (
                    fraction(completed * SECOND, audited["duration_ns"])
                    if offered
                    else None
                ),
                "goodput": (
                    fraction(on_time * SECOND, audited["duration_ns"])
                    if deadlines_known
                    else None
                ),
                "p99": tail_report["p99"],
                **resource_metrics(resources[kind], on_time),
            }
        if fixture == "shutdown":
            lifecycle = distributions.setdefault("@lifecycle", {}).setdefault(
                "shutdown_to_quiescence_ns", empty
            )
            if lifecycle["p99"] is None:
                unavailable.append("insufficient shutdown-to-quiescence observations")
            metrics["@lifecycle"] = {"p99": lifecycle["p99"]}
        known_deadlines = full_coverage and not any(self.deadlines_missing.values())
        total_on_time = (
            sum(populations[kind].get("on_time", 0) for kind in planned)
            if known_deadlines
            else None
        )
        metrics["@run"] = resource_metrics(resources["@run"], total_on_time)
        observation_status = {}
        for scope, values in metrics.items():
            observation_status[scope] = {}
            for metric, value in values.items():
                if not applicable(fixture, scope, metric) or (
                    len(self.plan["classes"]) == 1
                    and scope in self.plan["classes"]
                    and metric in COSTS
                ):
                    state = "inapplicable"
                elif not full_coverage:
                    values[metric] = None
                    state = "missing"
                elif value is not None:
                    state = "observed"
                elif metric == "p99" and (
                    scheduled.get(scope) or scope == "@lifecycle"
                ):
                    state = "insufficient-population"
                else:
                    state = "missing"
                observation_status[scope][metric] = state
        return {
            **self.sources(),
            "matched": True,
            "audit": audited,
            "effective_arm": self.descriptor["arms"][self.arm]["effective"],
            "invariant_native_settings": self.invariants,
            "quality_reasons": sorted(quality),
            "nonreplaceable_reasons": sorted(unusable),
            "hard_failures": sorted(self.hard),
            "unavailable": unavailable,
            "resources": resources,
            "resource_observation_blocks": dict(self.resource_counts),
            "observed_resource_totals_or_peaks": dict(self.resources),
            "drain": dict(self.drains),
            "lost_records": (
                self.losses["total"]
                if self.losses["observed_blocks"] == count
                else None
            ),
            "lag_by_class": {kind: dict(values) for kind, values in self.lags.items()},
            "lifecycle": distributions.get("@lifecycle", {}),
            "metrics": metrics,
            "metric_observations": observation_status,
        }

    def sources(self):
        return {
            "path": str(self.source["path"]),
            "expected_sha256": self.source["sha256"],
            "sha256": self.hasher.hexdigest() if self.complete else None,
            "bytes_read": self.file_bytes,
            "blocks_read": self.block_index,
            "started_monotonic_ns": self.started_ns,
            "finished_monotonic_ns": self.finished_ns,
            "observed_ledger_sequence_sha256": self.sequence.ordered.hexdigest(),
            "observed_effective_work_sha256": self.observed_effective_work_sha256,
            "block_status_counts": dict(self.block_counts),
            "noncaptured_blocks": self.invalid_blocks,
        }


def load_whole_pair(report, descriptor, receipt, plan, directory, capture_errors):
    """Audit the original streams before offering any effects to the scorer."""
    report["arm_descriptor"] = descriptor
    report["observed_ledger_sha256"] = None
    if receipt is None:
        report["reasons"].append("no receipt for planned slot")
        return report
    area = expected_geometry(descriptor, plan["classes"])
    streams = {}
    try:
        require(receipt.keys() <= {"order", *ARMS}, "unknown whole-arm receipt member")
        require(
            receipt["order"] == report["order"],
            "receipt arm order differs from frozen slot",
        )
        for arm in ARMS:
            if arm not in receipt:
                report["reasons"].append(f"{arm}: capture unavailable")
                continue
            source = receipt[arm]
            require(source.keys() == {"path", "sha256"}, "invalid whole-arm stream pin")
            check_sha256(source["sha256"])
            streams[arm] = ArmEvidence(
                directory / source["path"], source, descriptor, arm, area, plan
            )
        if len(streams) != 2:
            # There is no matched comparison, but still audit any supplied
            # stream and retain its observed bytes and noncaptured blocks.
            for stream in streams.values():
                for _ in stream:
                    pass
            return report | {"status": "invalid"}
        audited = match_pair(
            streams["fixed"],
            streams["candidate"],
            area,
            descriptor["master"],
            descriptor["pair"],
            descriptor["geometry"]["blocks"],
        )
        report["observed_ledger_sha256"] = report["ledger_sha256"]
        report["_effective_blocks"] = frozenset(streams["fixed"].sequence.effective)
        report["audit"] = {
            key: value for key, value in audited.items() if key != "arms"
        }
        require(
            None in (streams["fixed"].invariants, streams["candidate"].invariants)
            or same(streams["fixed"].invariants, streams["candidate"].invariants),
            "effective native resource or placement settings differ between arms",
        )
        for arm, stream in streams.items():
            report["arms"][arm] = stream.report(audited["arms"][arm])
    except capture_errors as error:
        report["reasons"].append(str(error))
        return report | {"status": "invalid"}
    finally:
        for arm, stream in streams.items():
            report["arms"].setdefault(arm, stream.sources())
    arms = report["arms"]
    for arm, item in arms.items():
        report["reasons"].extend(
            f"{arm}: {reason}"
            for reason in item["quality_reasons"] + item["nonreplaceable_reasons"]
        )
    if audited["comparison_reason"]:
        report["reasons"].append(audited["comparison_reason"])
    if (
        descriptor["adapter"] == "native-blocks"
        and descriptor["geometry"]["blocks"] != area["blocks_per_arm"]
    ):
        report["reasons"].append("scaled-development-arm")
    if (
        audited["comparison_reason"]
        or any(item["nonreplaceable_reasons"] for item in arms.values())
        or "scaled-development-arm" in report["reasons"]
    ):
        return report | {"status": "unqualified"}
    if streams["fixed"].source["sha256"] == streams["candidate"].source["sha256"]:
        return report | {
            "status": "invalid",
            "reasons": ["arms share the same receipt bytes"],
        }
    if any(item["quality_reasons"] for item in arms.values()):
        return report | {
            "status": "invalid",
            "replaceable": not any(item["hard_failures"] for item in arms.values()),
        }
    return report | {"status": "observed"}
