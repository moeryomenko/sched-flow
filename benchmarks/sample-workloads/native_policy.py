"""Reconcile the five policy controls with their native observations."""

from errno import ECANCELED

from sample_accounting import encode, ns

# The installed runtime fixture supports Linux x86-64. Its independent arena
# retains exactly one base page (sysconf(_SC_PAGESIZE)), not a huge page.
SHUTDOWN_ARENA_BYTES = 4096
ROOTS_SEALED = 0  # flow_error::roots_sealed
OPEN_REJECTIONS = (1, 10)  # flow_error::{contended, frontier_exhausted}
APPLICATION_CALLBACK = 1  # runtime_io_shutdown_obligation::application_callback
SCHEDULED_IO = 2
LAST_IO_OBLIGATION = 10  # runtime_io_shutdown_obligation::lane_retirement

POLICIES = {
    "scan": ("admission", {"fixed": "fixed", "observe": "observe"}),
    "file": (
        "mailbox",
        {
            "fixed": "yield-poll",
            "repeat": "yield-poll",
            "wait-for-offer": "wait-for-offer",
        },
    ),
    "cancel": (
        "retirement_order",
        {"cancel": "io-first", "retirement-first": "retirement-first"},
    ),
    "memory": (
        "page_release",
        {"memory": "discard-on-return", "keep-pages": "keep-pages"},
    ),
    "shutdown": (
        "quiescence_wait",
        {"shutdown": "park-quiescence", "poll-quiescence": "poll-quiescence"},
    ),
}
LEGACY_MODE = {
    "scan": "observe",
    "file": "fixed",
    "cancel": "cancel",
    "memory": "memory",
    "shutdown": "shutdown",
}


def cancel_phases(trace, raw):
    phases = {name: 0 for name in ("idle", "queued", "committed")}
    targets = [
        (offer, event)
        for offer, event in zip(trace["offers"], raw["events"], strict=True)
        if offer["kind"] == "target"
    ]
    for (offer, event), stop in zip(targets, raw["stops"], strict=True):
        if stop["id"] != offer["id"]:
            raise ValueError("cancel stop is not bound to its ledger target")
        if event["status"] != "accepted":
            continue
        phase = offer["target_phase"]
        phases[phase] += 1
        stop_time = ns(stop["stop_ns"])
        returned = ns(stop["payload_returned_ns"])
        amount = ns(stop["confirmed_bytes"])
        committed = phase == "committed"
        if (
            stop["phase"] != phase
            or ns(offer["stop_ns"]) > stop_time
            or not stop_time <= ns(event["finish_ns"]) <= returned
            or ns(stop["stop_to_payload_return_ns"]) != returned - stop_time
            or stop["slot_at_stop"] is not (phase != "idle")
            or ns(stop["owned_native_at_stop"]) != int(committed)
            or amount > 64
        ):
            raise ValueError("cancel chronology or obligation disagrees with its phase")
        if committed:
            cqe = stop["target_cqe_result"]
            native_id = stop["native_request"]["native"]
            if (
                not ns(stop["commit_ns"])
                <= stop_time
                <= ns(stop["target_cqe_ns"])
                <= ns(stop["callback_retired_ns"])
                <= event["finish_ns"]
                or type(native_id) is not int
                or not 0 < native_id < 2**64
                or type(cqe) is not int
                or cqe != amount
                and (cqe != -ECANCELED or amount != 0)
            ):
                raise ValueError(
                    "committed target did not retire its native obligation"
                )
        elif (
            stop.get("commit_ns") is not None
            or stop.get("target_cqe_ns") is not None
            or amount
            or ns(stop["outcome_code"]) != 2
        ):
            raise ValueError("precommit cancel target claims native effects")
    if encode(phases) != encode(raw["phase_counts"]):
        raise ValueError("cancel phase counts disagree with admitted targets")
    return phases


def observing_held_callback(point, held):
    return (
        point["managed_slot_occupied"] is True
        and ns(point["io_obligation_code"]) == APPLICATION_CALLBACK
        and ns(point["unfinished_runtime_offer"]) == ns(held["runtime_offer"])
    )


def shutdown_checkpoint(point, submitted, owners, held_window, sealed, release, quiet):
    sample = ns(point["sample_ns"])
    quiescent = point["execution_quiescent"]
    roots = point["root_publications_pending"]
    slot = point["managed_slot_occupied"]
    cpu = point["cpu_work_pending"]
    retiring = point["callback_retirement_pending"]
    active = ns(point["active_flows"])
    validating = ns(point["validating"])
    device = ns(point["device_operations"]) + ns(point["device_bytes"])
    obligation = ns(point["io_obligation_code"])
    unfinished, age = point["unfinished_runtime_offer"], point["unfinished_age_ns"]
    if (
        point["requested"] is not True
        or not sealed <= sample <= release
        or any(type(flag) is not bool for flag in (quiescent, roots, slot, retiring))
        or (cpu is not None and type(cpu) is not bool)
        or active > 1
        or validating > 1
        or obligation > LAST_IO_OBLIGATION
    ):
        raise ValueError("invalid shutdown checkpoint")
    if (
        quiescent
        and (
            roots
            or slot
            or cpu
            or retiring
            or active
            or device
            or obligation
            or unfinished is not None
            or age is not None
        )
        or sample > quiet
        and not quiescent
    ):
        raise ValueError("shutdown checkpoint contradicts execution quiescence")

    # Status and metrics are read separately between sample and release.
    # A rejected gate entry can increment validation but never own a root.
    validation_pending = any(
        event["submit_ns"] <= release and sample <= event["decision_ns"]
        for event in submitted
    )
    publishing = any(
        event["submit_ns"] < sealed
        and sample <= min(event["decision_ns"], quiet)
        and event.get("rejection_code") != ROOTS_SEALED
        for event in submitted
    )
    if (roots and not publishing) or (validating and not validation_pending):
        raise ValueError("shutdown checkpoint has no matching in-flight submission")

    # Each offer holds the sole slot at most until the next acceptance or
    # quiescence. The receiver stamps finish before returning this slot.
    read_limit = min(release, quiet)
    live_slots = {
        event["runtime_offer"]: (event, min(end, read_limit))
        for event, end in owners
        if max(sample, event["accept_ns"]) <= min(end, read_limit)
    }
    if quiescent and any(event["finish_ns"] > release for event, _ in owners):
        raise ValueError("shutdown checkpoint precedes accepted callback completion")

    # The fixture submits only control-domain tasks and receiver deliveries.
    # Pending provider close can be independent of any flow; application CPU
    # work, FILE/device work and queued native callback destruction cannot.
    callback = any(
        event["receiver_delivery_ns"] <= end for event, end in live_slots.values()
    ) or (
        held_window is not None
        and max(sample, held_window[0]) <= min(read_limit, held_window[1])
    )
    flow_active = any(
        sample <= event["flow_retired_ns"] for event, _ in live_slots.values()
    )
    if (
        (active and not flow_active)
        or (slot and not live_slots and not publishing)
        or cpu
        or retiring
        or device
        or obligation == SCHEDULED_IO
        or (obligation == APPLICATION_CALLBACK and not callback)
    ):
        raise ValueError("shutdown checkpoint claims execution without a live owner")

    # The control task can only retire after it returns. If the task
    # already entered at the sample clock, it is still blocked during
    # both reads because the coordinator releases it after the checkpoint.
    if held_window is not None and held_window[0] <= sample and not active:
        raise ValueError("shutdown checkpoint lost the held active flow")

    if (unfinished is None) != (age is None):
        raise ValueError("shutdown checkpoint has incomplete unfinished offer evidence")
    if unfinished is None:
        return None

    owner = live_slots.get(ns(unfinished))
    age = ns(age)
    if owner is None:
        raise ValueError("shutdown checkpoint has no matching unfinished offer")
    event, end = owner
    # A fixed runtime offer timestamp lies between submit and acceptance.
    # Intersect the read times implied by the age with this offer's lifetime.
    earliest = max(sample, event["accept_ns"], event["submit_ns"] + age)
    latest = min(end, event["accept_ns"] + age)
    if earliest > latest or (sample > event["finish_ns"] and not slot):
        raise ValueError("shutdown checkpoint has no matching unfinished offer")
    return ns(unfinished), age


def shutdown_chronology(trace, raw):
    seal, sealed = ns(raw["seal_start_ns"]), ns(raw["seal_return_ns"])
    release, quiet = ns(raw["callback_release_ns"]), ns(raw["quiescent_ns"])
    joined, reclaimed = ns(raw["joined_ns"]), ns(raw["reclaimed_ns"])
    held_enter = raw["held_callback_entered_ns"]
    held_return = raw["held_callback_returned_ns"]
    held = raw["events"][0]
    has_held = held["status"] == "accepted"
    if (
        not trace["seal_ns"] <= seal <= sealed <= release <= joined <= reclaimed
        or not seal <= quiet <= joined
        or has_held != (held_enter is not None)
        or has_held != (held_return is not None)
        or has_held
        and not (
            ns(held["accept_ns"]) <= ns(held_enter) <= ns(held_return)
            and release <= held_return <= ns(held["flow_retired_ns"])
        )
    ):
        raise ValueError("shutdown seal, drain and reclaim chronology is invalid")

    at_seal = raw["at_seal"]
    sample = ns(at_seal["sample_ns"])
    if has_held and (
        at_seal["execution_quiescent"]
        or held_enter <= sample
        and not observing_held_callback(at_seal, held)
    ):
        raise ValueError("shutdown seal checkpoint contradicts its live obligations")
    timeout = raw["timeout"]
    if trace["timeout_control"]:
        deadline = ns(raw["observation_deadline_ns"])
        if (
            not has_held
            or raw["timed_out"] is not True
            or timeout is None
            or deadline != sealed + 5_000_000
            or not max(deadline, sample) <= ns(timeout["sample_ns"]) <= release
            or timeout["requested"] is not True
            or timeout["execution_quiescent"] is not False
            or not observing_held_callback(timeout, held)
        ):
            raise ValueError("shutdown timeout did not observe the held callback")
    elif raw["timed_out"] is not False or timeout is not None:
        raise ValueError("shutdown reports an unrequested timeout")

    counts = dict(
        pre_seal_accepted=0,
        pre_seal_rejected=0,
        post_seal_rejected=0,
        seal_boundary_offers=0,
    )
    submitted = []
    accepted = []
    for event in raw["events"]:
        status = event["status"]
        if status == "unsubmitted":
            if any(
                key in event
                for key in (
                    "seal_phase",
                    "runtime_offer",
                    "reject_ns",
                    "rejection_code",
                    "accept_ns",
                    "flow_retired_ns",
                    "receiver_delivery_ns",
                )
            ):
                raise ValueError("unsubmitted shutdown work claims a disposition")
            continue
        submitted.append(event)
        if ns(event["runtime_offer"]) != len(submitted):
            raise ValueError(
                "shutdown disposition has the wrong runtime offer identity"
            )
        submit, decision = ns(event["submit_ns"]), ns(event["decision_ns"])
        if decision > joined:
            raise ValueError("shutdown decision followed producer join")
        if submit >= sealed:
            phase = "post"
            if status != "rejected":
                raise ValueError("post-seal work passed root admission")
            counts["post_seal_rejected"] += 1
        elif decision < seal:
            phase = "pre"
            counts[f"pre_seal_{status}"] += 1
        else:
            phase = "overlap"
            counts["seal_boundary_offers"] += 1
        if event["seal_phase"] != phase:
            raise ValueError("shutdown seal classification disagrees with the clocks")
        if status == "accepted":
            accepted.append(event)
            if (
                "rejection_code" in event
                or "reject_ns" in event
                or not ns(event["accept_ns"])
                <= ns(event["flow_retired_ns"])
                <= ns(event["receiver_delivery_ns"])
                <= ns(event["finish_ns"])
                <= quiet
            ):
                raise ValueError(
                    "accepted shutdown work did not finish before quiescence"
                )
        else:
            rejected, code = ns(event["reject_ns"]), ns(event["rejection_code"])
            allowed = (ROOTS_SEALED,) if phase == "post" else OPEN_REJECTIONS
            if phase == "overlap" and seal <= rejected:
                allowed += (ROOTS_SEALED,)
            if (
                not submit <= rejected <= decision
                or code not in allowed
                or "flow_retired_ns" in event
                or "receiver_delivery_ns" in event
            ):
                raise ValueError(
                    f"invalid shutdown {phase}-seal rejection code or time"
                )
    if any(ns(raw[key]) != count for key, count in counts.items()):
        raise ValueError("shutdown seal counts disagree with native dispositions")
    successors = [event["accept_ns"] for event in accepted[1:]]
    owners = list(zip(accepted, successors + [quiet]))
    if any(event["finish_ns"] > end for event, end in owners):
        raise ValueError("shutdown offers overlap in the sole managed slot")
    held_window = (held_enter, held_return) if has_held else None
    bounds = (submitted, owners, held_window, sealed, release, quiet)
    first = shutdown_checkpoint(at_seal, *bounds)
    if timeout is not None:
        last = shutdown_checkpoint(timeout, *bounds)
        # Both snapshots use the same offer clock for a continuously held ID.
        if first and last and first[0] == last[0] and first[1] > last[1]:
            raise ValueError("shutdown checkpoint unfinished offer age runs backward")


def inspect_policy(fixture, trace, raw, controls, mode):
    dimension, settings = POLICIES[fixture]
    if mode not in settings:
        raise ValueError(f"unavailable native {fixture} policy")
    version = controls.get("policy_evidence_version")
    if version is None and "policy" not in raw:
        if mode == LEGACY_MODE[fixture] or (fixture == "file" and mode == "repeat"):
            return {}, {}, False
        raise ValueError(f"missing native {fixture} policy provenance")
    if type(version) is not int or version != 1 or "policy" not in raw:
        raise ValueError(f"missing or invalid native {fixture} policy provenance")
    policy = raw["policy"]
    setting = settings[mode]
    if policy["setting"] != setting or ns(raw["cpu"]) != controls["cpu"]:
        raise ValueError(
            f"native {fixture} policy or placement contradicts the request"
        )

    limits = {"cpu": raw["cpu"]}
    if fixture != "memory":
        threads = ns(raw["runtime_threads"])
        backing = ns(raw["runtime_backing_bytes"])
        if threads != (3 if fixture in ("scan", "shutdown") else 0) or not backing:
            raise ValueError(f"native {fixture} runtime resource envelope mismatch")
        limits.update(runtime_threads=threads, runtime_backing_bytes=backing)

    if fixture == "scan":
        credits = (
            [514_000_000_000, 257_000_000_000, 64_000_000_000, 64_000_000_000]
            if setting == "fixed"
            else [0] * 4
        )
        rates = [1_000_000] * 4 if setting == "fixed" else None
        if encode(policy["startup_root_credits"]) != encode(credits) or encode(
            policy["root_rate"]
        ) != encode(rates):
            raise ValueError("scan startup credits do not confirm its admission policy")
        limits["payload_bytes"] = ns(
            raw["resources"]["resident_payload_capacity_bytes"]
        )
        limits["llc"] = {
            key: raw["llc"][key]
            for key in ("bytes", "level", "line_bytes", "shared_cpus")
        }
        exercised = raw["runtime_counts"]["offered"] > 0
    elif fixture == "file":
        active = ns(raw["runtime_counts"]["offered"])
        acquired, yielded = ns(policy["acquires"]), ns(policy["yields"])
        waits = setting == "wait-for-offer"
        if (
            ns(raw["mailbox_slots"]) != 1
            or acquired != (active + 1 if waits else 0)
            or (waits and yielded)
        ):
            raise ValueError("FILE mailbox counters do not confirm its wait policy")
        limits.update(
            backend=raw["backend"],
            mailbox_slots=raw["mailbox_slots"],
            arena_bytes=raw["arena_capacity_bytes"],
            scratch_bytes=raw["scratch_file_bytes"],
            descriptors=raw["max_fixture_descriptors"],
            active_flows=raw["max_active_flows"],
        )
        exercised = active > 0 and (waits or yielded > 0)
    elif fixture == "cancel":
        io_first = ns(policy["io_first_turns"])
        retirement_first = ns(policy["retirement_first_turns"])
        alternate = setting == "retirement-first"
        if (alternate and io_first) or (not alternate and retirement_first):
            raise ValueError("cancel post-stop turns disagree with the requested order")
        phases = cancel_phases(trace, raw)
        exercised = all(phases.values()) and (io_first + retirement_first > 0)
    elif fixture == "memory":
        returns = sum(
            offer["kind"] == "return" and event["status"] == "accepted"
            for offer, event in zip(trace["offers"], raw["events"], strict=True)
        )
        if ns(policy["discarded_units"]) != (returns if mode == "memory" else 0):
            raise ValueError("discard count disagrees with memory return policy")
        limits.update(
            mapping_bytes=raw["mapping_cap_bytes"],
            retention_bytes=raw["retention_cap_bytes"],
        )
        exercised = returns > 0
    else:
        affinity = raw["caller_affinity"]
        if (
            not isinstance(affinity, list)
            or not affinity
            or [ns(cpu) for cpu in affinity] != sorted(set(affinity))
            or raw["cpu"] not in affinity
            or affinity != controls["caller_affinity"]
        ):
            raise ValueError("shutdown caller affinity does not bind role placement")
        limits["caller_affinity"] = affinity
        limits["held_arena_bytes"] = raw["reclamation"]["bytes_after_join"]
        parked = ns(policy["blocking_waits"])
        polled = ns(policy["polling_attempts"])
        if (
            parked > 1
            or (parked and setting == "poll-quiescence")
            or (polled and setting == "park-quiescence")
        ):
            raise ValueError(
                "shutdown quiescence wait counters disagree with the policy"
            )
        exercised = raw["held_callback_returned_ns"] is not None and parked + polled > 0
    return {dimension: setting}, limits, exercised
