"""Bounded offline resolution of untrusted release-inputs-v3 locators.

The caller authenticates each pin independently before reading its role, and
validates the final role set against the authenticated phase and manifest.
The map is transport, never an authority. No lifecycle decision is made here.
Signed roots are staged only by the fixed-role authenticated loader below.
"""

import copy
import hashlib
import json
import os
import stat
from contextlib import ExitStack
import re
import threading

import authority
import capture_binding
import request
import composition
import evidence_acceptance
import native_block_input
import native_evidence
import qualification
import scoring

_DIGEST = re.compile(r"[0-9a-f]{64}\Z")
_SINGLETONS = frozenset(
    (
        "v2-manifest",
        "v2-preflight",
        "phase-manifest",
        "methodology",
        "spec",
        "build-receipt",
        "reservation",
        "reservation-conditions",
        "lab-conditions",
        "cohort",
        "score-plan-index",
        "request",
        "owner-decision",
        "custodian-decision",
        "matrix-score",
        "evidence-index",
        "network-observation-index",
        "evidence-acceptance-request",
        "evidence-owner-decision",
        "evidence-custodian-decision",
    )
)
_CELL = frozenset(
    (
        "score-plan",
        "qualification",
        "evidence",
        "receipts",
        "score-report",
        "qualification-request",
        "qualification-owner-decision",
        "qualification-custodian-decision",
        "calibration-report",
        "calibration-manifest",
    )
)


def cell_role(kind, family, case, load):
    """Encode exact UTF-8 cell identities without normalization."""
    if kind not in _CELL or any(
        not isinstance(x, str) or not x for x in (family, case, load)
    ):
        raise ValueError("invalid cell role")
    try:
        return "/".join(
            (kind, *(x.encode("utf-8", "strict").hex() for x in (family, case, load)))
        )
    except UnicodeError as exc:
        raise ValueError("invalid UTF-8 identity") from exc


def required_phase_roles(phase, scope, cells):
    """Derive exact locator roles from independently validated phase inputs.

    This checks the selection's shape and uniqueness only. The caller must
    authenticate the selected phase, scope and ordered cell list independently.
    No mapped objects are opened and no authority or eligibility is established.
    """
    if (
        phase not in ("calibration", "held-out")
        or scope not in ("pre-capture", "post-capture")
        or not isinstance(cells, list)
        or not cells
        or any(
            not isinstance(cell, tuple)
            or len(cell) != 3
            or any(not isinstance(part, str) or not part for part in cell)
            for cell in cells
        )
        or len(set(cells)) != len(cells)
    ):
        raise ValueError("invalid independent phase, scope or cells")
    roles = [
        "v2-manifest",
        "v2-preflight",
        "phase-manifest",
        "methodology",
        "spec",
        "build-receipt",
        "reservation",
        "reservation-conditions",
        "lab-conditions",
        "cohort",
        "score-plan-index",
        "request",
        "owner-decision",
        "custodian-decision",
    ]
    kinds = ["score-plan"]
    if phase == "held-out":
        kinds += [
            "qualification",
            "qualification-request",
            "qualification-owner-decision",
            "qualification-custodian-decision",
            "calibration-report",
            "calibration-manifest",
        ]
    if scope == "post-capture":
        roles += [
            "matrix-score",
            "evidence-index",
            "evidence-acceptance-request",
            "evidence-owner-decision",
            "evidence-custodian-decision",
        ]
        kinds += ["evidence", "receipts", "score-report"]
    roles.extend(cell_role(kind, *cell) for cell in cells for kind in kinds)
    return tuple(roles)


def _role(value):
    if not isinstance(value, str):
        raise ValueError("invalid role")
    if value in _SINGLETONS:
        return
    parts = value.split("/")
    if len(parts) != 4 or parts[0] not in _CELL:
        raise ValueError("invalid role")
    try:
        decoded = [bytes.fromhex(x).decode("utf-8", "strict") for x in parts[1:]]
        if cell_role(parts[0], *decoded) != value:
            raise ValueError("noncanonical role")
    except (ValueError, UnicodeError) as exc:
        raise ValueError("invalid cell role") from exc


def _pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate JSON member")
        result[key] = value
    return result


def _constant(value):
    raise ValueError("non-finite JSON number")


class RoleResolver:
    """Read immutable snapshots under a caller-trusted directory descriptor.

    map_bytes is an already bounded transport snapshot, relative to directory_fd.
    max_file_bytes and max_total_bytes bound returned object bytes; repeated reads
    count again. The caller retains ownership of directory_fd and must keep it open.
    Reads are serialized except for stream callbacks; their loader reserves
    its allowance before releasing the lock, preserving the total byte bound.
    Call require_roles once the authoritative complete role set is known.
    """

    def __init__(
        self, directory_fd, map_bytes, *, max_map_bytes, max_file_bytes, max_total_bytes
    ):
        if (
            not isinstance(map_bytes, bytes)
            or any(
                type(n) is not int or n < 0
                for n in (max_map_bytes, max_file_bytes, max_total_bytes)
            )
            or len(map_bytes) > max_map_bytes
        ):
            raise ValueError("invalid bounds or map")
        try:
            obj = json.loads(
                map_bytes.decode("utf-8", "strict"),
                object_pairs_hook=_pairs,
                parse_constant=_constant,
            )
        except (UnicodeError, ValueError, RecursionError) as exc:
            raise ValueError("invalid role map") from exc
        if (
            not isinstance(obj, dict)
            or set(obj) != {"format", "objects"}
            or obj["format"] != "release-inputs-v3"
            or not isinstance(obj["objects"], list)
        ):
            raise ValueError("invalid role map")
        entries = {}
        for entry in obj["objects"]:
            if not isinstance(entry, dict) or set(entry) != {"role", "sha256", "path"}:
                raise ValueError("invalid role entry")
            role, pin, path = entry["role"], entry["sha256"], entry["path"]
            _role(role)
            if (
                role in entries
                or not isinstance(pin, str)
                or not _DIGEST.fullmatch(pin)
                or not isinstance(path, str)
                or not path
                or path.startswith("/")
                or "\\" in path
                or "\x00" in path
                or any(part in ("", ".", "..") for part in path.split("/"))
            ):
                raise ValueError("duplicate role or invalid entry")
            entries[role] = (pin, path)
        self._entries = entries
        self._directory_fd = directory_fd
        self._max_file = max_file_bytes
        self._remaining = max_total_bytes
        self._lock = threading.Lock()

    def require_roles(self, roles):
        """Reject absent, duplicate or extra roles against a trusted role list."""
        roles = list(roles)
        for role in roles:
            _role(role)
        if len(set(roles)) != len(roles) or set(roles) != set(self._entries):
            raise ValueError("role set mismatch")

    def require_phase_roles(self, *, phase, scope, cells):
        """Check exact role coverage without opening mapped objects."""
        self.require_roles(required_phase_roles(phase, scope, cells))

    def _read_snapshot_locked(self, directory_fd, path, pin):
        """Charge a bounded read, retaining its reservation if it fails.

        The caller holds self._lock. A failed read cannot reveal how many bytes
        were consumed, so it spends the full reservation before retrying.
        """
        reserved = min(self._max_file, self._remaining)
        if reserved <= 0:
            raise ValueError("snapshot byte budget exhausted")
        self._remaining -= reserved
        data = scoring.read_capture_snapshot(directory_fd, path, pin, reserved)
        self._remaining += reserved - len(data)
        return data

    def read(self, role, expected_sha256):
        """Return exact immutable bytes after checking an independent role pin."""
        _role(role)
        if not isinstance(expected_sha256, str) or not _DIGEST.fullmatch(
            expected_sha256
        ):
            raise ValueError("invalid independent pin")
        entry = self._entries.get(role)
        if entry is None or entry[0] != expected_sha256:
            raise ValueError("role missing or pin mismatch")
        with self._lock:
            data = self._read_snapshot_locked(
                self._directory_fd, entry[1], expected_sha256
            )
            return data

    def validate_pre_capture_metadata(
        self,
        *,
        trust_bytes,
        expected_trust_sha256,
        expected_phase,
        now_ns,
        expected_cells,
        expected_conditions_sha256,
        expected_lab_conditions_sha256,
        effective_blocks,
        expected_real_owner_key_id,
        expected_real_custodian_key_id,
        scorer,
        artifact_scope,
        arm_binary_roles,
        trusted_preflight,
        trusted_checkout,
    ):
        """Validate role-resolved pre-capture metadata on the trusted host.

        The caller independently authenticates trust and conditions pins, key
        identities, expected cells, published commitments, and binary roles.
        The injected scorer, preflight module, its loaded dependencies and host
        are trusted independently. The v2-preflight role digest checks source
        bytes only and does not authenticate the injected module identity.
        Qualification, custody and operational authorization remain separate.
        """
        self.require_phase_roles(
            phase=expected_phase, scope="pre-capture", cells=expected_cells
        )
        signed, owner, custodian = self.load_signed_root(
            trust_bytes,
            expected_trust_sha256,
            expected_mode="real",
            expected_phase=expected_phase,
            now_ns=now_ns,
        )
        trust = authority._parse(trust_bytes)
        record = authority._parse(signed)
        manifest_bytes = self.read("phase-manifest", trust["phase_manifest_sha256"])
        manifest = authority._parse(manifest_bytes)
        v2_bytes = self.read("v2-manifest", trust["v2_manifest_sha256"])
        v2 = authority._parse(v2_bytes)
        reasons = scoring.validate_phase_manifest(
            manifest, v2, trust["v2_manifest_sha256"], expected_phase, expected_cells
        )
        if reasons:
            raise ValueError(f"invalid phase manifest: {reasons}")
        self.read("v2-preflight", trust["v2_preflight_sha256"])
        self.read("methodology", manifest["methodology_sha256"])
        spec_bytes = self.read("spec", manifest["spec_sha256"])
        receipt_bytes = self.read("build-receipt", trust["build_receipt_sha256"])
        reservation_bytes = self.read("reservation", trust["reservation_sha256"])
        conditions_bytes = self.read(
            "reservation-conditions", expected_conditions_sha256
        )
        lab_conditions_bytes = self.read(
            "lab-conditions", expected_lab_conditions_sha256
        )
        cohort_bytes = self.read("cohort", record["cohort_commitment_sha256"])
        index_bytes = self.read("score-plan-index", record["score_plan_sha256"])
        cells = manifest["cells"]
        if [
            tuple(cell[k] for k in ("family", "case", "load")) for cell in cells
        ] != expected_cells:
            raise ValueError("phase cell coverage mismatch")
        plans = {
            identity: self.read(
                cell_role("score-plan", *identity), cell["score_plan_sha256"]
            )
            for identity, cell in zip(expected_cells, cells, strict=True)
        }
        composition.validate_real_metadata(
            trust_bytes=trust_bytes,
            expected_trust_sha256=expected_trust_sha256,
            owner_bytes=owner,
            custodian_bytes=custodian,
            expected_phase=expected_phase,
            now_ns=now_ns,
            request_bytes=signed,
            manifest_bytes=manifest_bytes,
            reservation_bytes=reservation_bytes,
            conditions_bytes=conditions_bytes,
            lab_conditions_bytes=lab_conditions_bytes,
            cohort_bytes=cohort_bytes,
            index_bytes=index_bytes,
            plans=plans,
            effective_blocks=effective_blocks,
            expected_conditions_sha256=expected_conditions_sha256,
            expected_lab_conditions_sha256=expected_lab_conditions_sha256,
            v2_manifest_bytes=v2_bytes,
            expected_real_owner_key_id=expected_real_owner_key_id,
            expected_real_custodian_key_id=expected_real_custodian_key_id,
            scorer=scorer,
            expected_cells=expected_cells,
            receipt_bytes=receipt_bytes,
            spec_bytes=spec_bytes,
            artifact_scope=artifact_scope,
            arm_binary_roles=arm_binary_roles,
            trusted_preflight=trusted_preflight,
            trusted_checkout=trusted_checkout,
        )

    def validate_report_bindings(
        self,
        *,
        matrix_sha256,
        manifest_sha256,
        evidence_index_sha256,
        expected_cells,
        replay_reports,
        cell_outcomes,
    ):
        """Resolve pinned reports and compare them with independent audit inputs.

        The caller independently authenticates the matrix, phase manifest and
        accepted evidence index digests, establishes ordered cell coverage and
        supplies audited outcomes and actual frozen replay results. This checks
        bindings only; it does not establish those inputs or release eligibility.
        """
        matrix_bytes = self.read("matrix-score", matrix_sha256)
        matrix = authority._parse(matrix_bytes)
        if (
            not isinstance(expected_cells, list)
            or not expected_cells
            or any(
                not isinstance(cell, tuple)
                or len(cell) != 3
                or any(not isinstance(part, str) or not part for part in cell)
                for cell in expected_cells
            )
            or len(set(expected_cells)) != len(expected_cells)
        ):
            raise ValueError("invalid independent cell coverage")
        if (
            not isinstance(matrix, dict)
            or set(matrix)
            != {"format", "manifest_sha256", "evidence_index_sha256", "cells", "status"}
            or matrix["format"] != "release-score-v3"
            or not isinstance(manifest_sha256, str)
            or not _DIGEST.fullmatch(manifest_sha256)
            or matrix["manifest_sha256"] != manifest_sha256
            or not isinstance(evidence_index_sha256, str)
            or not _DIGEST.fullmatch(evidence_index_sha256)
            or matrix["evidence_index_sha256"] != evidence_index_sha256
            or not isinstance(matrix["cells"], list)
            or len(matrix["cells"]) != len(expected_cells)
        ):
            raise ValueError("invalid matrix report or root bindings")
        reports = {}
        for key, row in zip(expected_cells, matrix["cells"]):
            if (
                not isinstance(row, dict)
                or set(row)
                != {"family", "case", "load", "status", "report_sha256", "reasons"}
                or tuple(row[name] for name in ("family", "case", "load")) != key
            ):
                raise ValueError("invalid matrix cell or order")
            pin = row["report_sha256"]
            reports[key] = (pin, self.read(cell_role("score-report", *key), pin))
        return scoring.validate_report_bindings(
            matrix_bytes,
            matrix_sha256,
            manifest_sha256,
            evidence_index_sha256,
            expected_cells,
            reports,
            replay_reports,
            cell_outcomes,
        )

    def resolve_replay_inputs(
        self,
        *,
        scorer,
        descriptor_bytes,
        cell,
        phase,
        expected_cell,
        manifest_sha256,
        build,
        synthetic_test=False,
    ):
        """Resolve plan and receipts for an accepted descriptor and manifest cell.

        The caller authenticates the descriptor through the evidence index and
        independently authenticates the manifest digest, cell, phase and build. Returned
        bytes are immutable snapshots. Capture directory resolution and the full
        receipt, attempt and raw capture audit remain replay responsibilities.
        """
        if type(descriptor_bytes) is not bytes:
            raise ValueError("invalid descriptor snapshot")
        descriptor = authority._parse(descriptor_bytes)
        if (
            not isinstance(cell, dict)
            or not isinstance(descriptor, dict)
            or not isinstance(expected_cell, tuple)
            or len(expected_cell) != 3
            or phase not in ("calibration", "held-out")
            or descriptor.get("format") != "release-evidence-v3"
            or descriptor.get("phase") != phase
            or not isinstance(manifest_sha256, str)
            or not _DIGEST.fullmatch(manifest_sha256)
            or descriptor.get("manifest_sha256") != manifest_sha256
            or tuple(descriptor.get(k) for k in ("family", "case", "load"))
            != expected_cell
            or tuple(cell.get(k) for k in ("family", "case", "load")) != expected_cell
        ):
            raise ValueError("descriptor cell or phase mismatch")
        plan_pin = cell.get("score_plan_sha256")
        if descriptor.get("score_plan_sha256") != plan_pin:
            raise ValueError("descriptor plan mismatch")
        plan_bytes = self.read(cell_role("score-plan", *expected_cell), plan_pin)
        scoring.validate_score_plan(
            scorer,
            plan_bytes,
            plan_pin,
            cell,
            phase,
            expected_cell,
            build,
            synthetic_test=synthetic_test,
        )
        receipts_bytes = self.read(
            cell_role("receipts", *expected_cell), descriptor.get("receipts_sha256")
        )
        try:
            receipts = scorer.decode_json(receipts_bytes)
            if (
                not isinstance(receipts, dict)
                or set(receipts) != {"format", "plan_sha256", "pairs"}
                or receipts["format"] != "paired-score-receipts-v1"
                or receipts["plan_sha256"] != plan_pin
                or not isinstance(receipts["pairs"], dict)
            ):
                raise ValueError("receipts plan mismatch")
        except (AttributeError, KeyError, TypeError, ValueError) as exc:
            raise ValueError("invalid receipts binding") from exc
        return plan_bytes, receipts_bytes

    def replay_cell(
        self,
        *,
        scorer,
        descriptor_bytes,
        descriptor_sha256,
        cell,
        phase,
        expected_cell,
        manifest_sha256,
        build_receipt_sha256,
        build,
        artifact_scope,
        capture_scope,
        arm_binary_roles,
        capture_pins,
        max_capture_bytes,
        max_total_bytes,
        synthetic_test=False,
    ):
        """Replay a pinned descriptor using captures relative to its receipts.

        The caller independently authenticates the descriptor pin, cell, build,
        scopes, per-arm capture pins and bounds. Metadata reads share this
        resolver's budget; capture reads have the separate supplied bounds.
        This does not establish evidence acceptance or release qualification.
        """
        if (
            type(descriptor_bytes) is not bytes
            or not isinstance(descriptor_sha256, str)
            or not _DIGEST.fullmatch(descriptor_sha256)
            or hashlib.sha256(descriptor_bytes).hexdigest() != descriptor_sha256
        ):
            raise ValueError("descriptor pin mismatch")
        evidence = self.read(cell_role("evidence", *expected_cell), descriptor_sha256)
        if evidence != descriptor_bytes:
            raise ValueError("descriptor snapshots differ")
        plan_bytes, receipts_bytes = self.resolve_replay_inputs(
            scorer=scorer,
            descriptor_bytes=evidence,
            cell=cell,
            phase=phase,
            expected_cell=expected_cell,
            manifest_sha256=manifest_sha256,
            build=build,
            synthetic_test=synthetic_test,
        )
        descriptor = authority._parse(evidence)
        role = cell_role("receipts", *expected_cell)
        path = self._entries[role][1].split("/")
        if not all(
            hasattr(os, name) for name in ("O_DIRECTORY", "O_NOFOLLOW", "O_NONBLOCK")
        ):
            raise ValueError("safe descriptor-relative reading unsupported")
        with ExitStack() as stack:
            parent = self._directory_fd
            if not stat.S_ISDIR(os.fstat(parent).st_mode):
                raise ValueError("trusted descriptor is not a directory")
            for part in path[:-1]:
                parent = os.open(
                    part,
                    os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_NONBLOCK,
                    dir_fd=parent,
                )
                stack.callback(os.close, parent)
            # Re-read through the same retained directory used for captures.
            with self._lock:
                current = self._read_snapshot_locked(
                    parent, path[-1], descriptor["receipts_sha256"]
                )
            if current != receipts_bytes:
                raise ValueError("receipt snapshots differ")
            return scoring.replay_cell(
                scorer=scorer,
                evidence_bytes=evidence,
                evidence_sha256=descriptor_sha256,
                plan_bytes=plan_bytes,
                plan_sha256=cell["score_plan_sha256"],
                receipts_bytes=current,
                receipts_sha256=descriptor["receipts_sha256"],
                cell=cell,
                phase=phase,
                expected_cell=expected_cell,
                manifest_sha256=manifest_sha256,
                build_receipt_sha256=build_receipt_sha256,
                build=build,
                artifact_scope=artifact_scope,
                capture_scope=capture_scope,
                arm_binary_roles=arm_binary_roles,
                directory_fd=parent,
                capture_pins=capture_pins,
                max_capture_bytes=max_capture_bytes,
                max_total_bytes=max_total_bytes,
                synthetic_test=synthetic_test,
            )

    def load_signed_root(
        self,
        trust_bytes,
        expected_trust_sha256,
        *,
        expected_mode,
        expected_phase,
        now_ns,
        cell=None,
    ):
        """Return the exact signed triplet after both decisions authenticate it.

        The map digests are transport checks only. For qualification, cell
        selects locator roles; callers must bind the signed qualification digest
        to the independently selected cell before accepting qualification.
        """
        if expected_phase in ("calibration", "held-out") and cell is None:
            roles = ("request", "owner-decision", "custodian-decision")
        elif expected_phase == "evidence-acceptance" and cell is None:
            roles = (
                "evidence-acceptance-request",
                "evidence-owner-decision",
                "evidence-custodian-decision",
            )
        elif (
            expected_phase == "qualification"
            and isinstance(cell, tuple)
            and len(cell) == 3
        ):
            roles = tuple(
                cell_role(kind, *cell)
                for kind in (
                    "qualification-request",
                    "qualification-owner-decision",
                    "qualification-custodian-decision",
                )
            )
        else:
            raise ValueError("invalid signed root phase or cell")
        with self._lock:
            staged = []
            for role in roles:
                entry = self._entries.get(role)
                if entry is None:
                    raise ValueError("signed root role missing")
                data = self._read_snapshot_locked(
                    self._directory_fd, entry[1], entry[0]
                )
                staged.append(data)
            authority.validate_authority(
                trust_bytes,
                expected_trust_sha256,
                *staged,
                expected_mode=expected_mode,
                expected_phase=expected_phase,
                now_ns=now_ns,
            )
            return tuple(staged)

    def resolve_native_synthetic(
        self,
        *,
        trust_bytes,
        expected_trust_sha256,
        expected_phase,
        now_ns,
        expected_original_request_sha256,
        expected_cells,
        plan_pins,
        index_locators,
        limits,
        bounds,
        scan_ledger=None,
        scan_ledger_pins=None,
        cpu_adapter=None,
        cpu_ledger_pins=None,
        tcp_adapter=None,
        tcp_ledger_pins=None,
        file_adapter=None,
        cancel_pressure=None,
        io_ledger_pins=None,
        io_bindings=None,
        stream_sink=None,
        capacity_gate=None,
        chunked_limits=None,
        disk_scratch=None,
    ):
        """Resolve synthetic native snapshots; establish no operational authority.

        The caller independently authenticates the trust and original-request
        pins, ordered cells, plan-role pins, directory and resource bounds.
        Scan requires an independently trusted scan_ledger validator and
        independently authenticated ordered scan_ledger_pins for each cell.
        CPU and TCP cells require trusted adapters and independently pinned ledgers.
        Index locators are root-relative transport paths keyed by cell identity;
        block paths inside each index are also relative to that same root.
        Optional chunked_limits enables v2 indexes with bounded chunk files,
        records and serialized metadata; default loading accepts v1 only.
        Resolver and loader budgets partition the total: all metadata reads
        consume this resolver's budget, then loader reads consume the remainder.
        An optional trusted stream_sink receives verified payloads only after
        complete index validation. It must return None, release payload references
        and keep any effects rollback-safe and results unpublished until success.
        It runs outside the resolver lock against a reserved byte allowance;
        failures retain that allowance and never return a completed result.
        An opt-in capacity gate derives verifier-owned requirements from
        independently pinned frozen plans before any arm-index reads. Its
        success is necessary only and grants no qualification authority.
        """
        if (
            expected_phase not in ("calibration", "held-out")
            or type(expected_cells) is not list
            or not expected_cells
            or any(
                type(c) is not tuple
                or len(c) != 3
                or any(type(x) is not str or not x for x in c)
                for c in expected_cells
            )
            or len(set(expected_cells)) != len(expected_cells)
            or type(plan_pins) is not dict
            or set(plan_pins) != set(expected_cells)
            or type(index_locators) is not dict
            or set(index_locators) != set(expected_cells)
        ):
            raise ValueError("invalid independent native inputs")
        roles = [
            "request",
            "phase-manifest",
            "evidence-index",
            "score-plan-index",
            "evidence-acceptance-request",
            "evidence-owner-decision",
            "evidence-custodian-decision",
        ]
        roles.extend(
            cell_role(kind, *cell)
            for cell in expected_cells
            for kind in ("score-plan", "evidence")
        )
        self.require_roles(roles)
        acceptance, owner, custodian = self.load_signed_root(
            trust_bytes,
            expected_trust_sha256,
            expected_mode="synthetic",
            expected_phase="evidence-acceptance",
            now_ns=now_ns,
        )
        trust = authority._parse(trust_bytes)
        signed = authority._parse(acceptance)
        original = self.read("request", expected_original_request_sha256)
        manifest = self.read("phase-manifest", trust["phase_manifest_sha256"])
        index_bytes = self.read("evidence-index", signed["evidence_index_sha256"])
        index = authority._parse(index_bytes)
        try:
            entries = index["entries"]
            if type(entries) is not list or len(entries) != len(expected_cells):
                raise ValueError("native descriptor coverage mismatch")
            pins = [entry["sha256"] for entry in entries]
            reasons = scoring.validate_evidence_index(
                index, trust["phase_manifest_sha256"], pins
            )
            if reasons or len(set(pins)) != len(pins):
                raise ValueError("invalid native evidence index")
            descriptors = []
            parent = self._entries["evidence-index"][1].split("/")[:-1]
            for cell, entry, pin in zip(expected_cells, entries, pins, strict=True):
                descriptor = self.read(cell_role("evidence", *cell), pin)
                path = native_block_input._path(entry["path"])
                with self._lock:
                    indexed = self._read_snapshot_locked(
                        self._directory_fd, "/".join((*parent, path)), pin
                    )
                if indexed != descriptor:
                    raise ValueError("descriptor snapshots differ")
                descriptors.append(descriptor)
        except (KeyError, TypeError) as exc:
            raise ValueError("invalid native evidence index") from exc
        record = authority._parse(original)
        plan_index = self.read("score-plan-index", record["score_plan_sha256"])
        plans = [
            self.read(cell_role("score-plan", *cell), plan_pins[cell])
            for cell in expected_cells
        ]
        for raw in plans:
            envelope = authority._parse(raw)
            if (
                type(envelope) is not dict
                or envelope.get("format") != "successor-native-score-plan-v2"
            ):
                raise ValueError("strict native score plan v2 required")
        binding = native_evidence.validate(
            acceptance_args=dict(
                trust_bytes=trust_bytes,
                expected_trust_sha256=expected_trust_sha256,
                expected_mode="synthetic",
                expected_phase=expected_phase,
                now_ns=now_ns,
                original_request_bytes=original,
                expected_original_request_sha256=expected_original_request_sha256,
                phase_manifest_bytes=manifest,
                acceptance_request_bytes=acceptance,
                owner_bytes=owner,
                custodian_bytes=custodian,
                evidence_index_bytes=index_bytes,
            ),
            expected_cells=expected_cells,
            plan_bytes=plans,
            plan_pins=plan_pins,
            plan_index_bytes=plan_index,
            descriptor_bytes=descriptors,
            limits=limits,
            scan_ledger=scan_ledger,
            scan_ledger_pins=scan_ledger_pins,
            cpu_adapter=cpu_adapter,
            cpu_ledger_pins=cpu_ledger_pins,
            tcp_adapter=tcp_adapter,
            tcp_ledger_pins=tcp_ledger_pins,
            file_adapter=file_adapter,
            cancel_pressure=cancel_pressure,
            io_ledger_pins=io_ledger_pins,
            io_bindings=io_bindings,
        )
        capacity = None
        if capacity_gate is not None:
            import native_capacity

            if type(capacity_gate) is not dict or set(capacity_gate) != {
                "scorer",
                "frozen_plan_bytes",
                "frozen_plan_pins",
                "max_plan_bytes",
                "max_total_plan_bytes",
            }:
                raise ValueError("invalid capacity gate")
            capacity = native_capacity.validate(binding["plans"], **capacity_gate)
        cells = [
            dict(plan=plan, indexes=index_locators[key])
            for key, plan in zip(expected_cells, binding["plans"], strict=True)
        ]
        expected = [
            dict(phase=expected_phase, cell=list(key)) for key in expected_cells
        ]
        if (
            type(bounds) is not dict
            or set(bounds) != {"index_bytes", "block_bytes", "total_bytes"}
            or any(type(value) is not int or value <= 0 for value in bounds.values())
        ):
            raise ValueError("invalid native loader bounds")
        if stream_sink is not None and not callable(stream_sink):
            raise ValueError("invalid trusted stream sink")

        def load_reserved(loader_bounds):
            return native_block_input.load(
                self._directory_fd,
                expected,
                cells,
                binding["arm_index_pins"],
                limits,
                loader_bounds,
                distinct_blocks=True,
                scan_ledger=scan_ledger,
                cpu_adapter=cpu_adapter,
                tcp_adapter=tcp_adapter,
                file_adapter=file_adapter,
                cancel_pressure=cancel_pressure,
                stream_sink=stream_sink,
                chunked_limits=chunked_limits,
                disk_scratch=disk_scratch,
            )

        # Failed loads retain their reservation. Legacy loading stays serialized;
        # trusted stream callbacks run outside the non-reentrant resolver lock.
        with self._lock:
            loader_bounds = dict(bounds)
            loader_bounds["total_bytes"] = min(bounds["total_bytes"], self._remaining)
            for name in ("index_bytes", "block_bytes"):
                loader_bounds[name] = min(loader_bounds[name], self._max_file)
            reserved = loader_bounds["total_bytes"]
            self._remaining -= reserved
            if stream_sink is None:
                result = load_reserved(loader_bounds)
                self._remaining += reserved - result["total_bytes"]
                if capacity is not None:
                    result["capacity"] = capacity
                return result
        result = load_reserved(loader_bounds)
        with self._lock:
            self._remaining += reserved - result["total_bytes"]
        if capacity is not None:
            result["capacity"] = capacity
        return result

    def validate_qualification(
        self,
        *,
        trust_bytes,
        expected_trust_sha256,
        expected_mode,
        now_ns,
        heldout_manifest_bytes,
        v2_manifest_bytes,
        expected_cells,
        cell_identity,
        calibration_index_bytes,
        calibration_descriptor_sha256s,
        calibration_descriptors,
        verified_artifact_scope,
        scorer=None,
        independent_build=None,
    ):
        """Resolve and validate one cell's signed qualification bindings.

        The caller supplies immutable held-out and v2 snapshots, an independently
        resolved calibration index snapshot and ordered descriptor digests, and
        the expected cell matrix. The index has no qualification role: its
        provenance and the descriptor audits remain the caller's responsibility.
        The artifact scope must come from the independently verified build receipt.
        V4 also requires a trusted scorer and an independently verified build
        identity. The held-out manifest pins the score-plan role resolved here.
        This validates bindings only, not measurements or release eligibility.
        """
        request, owner, custodian = self.load_signed_root(
            trust_bytes,
            expected_trust_sha256,
            expected_mode=expected_mode,
            expected_phase="qualification",
            now_ns=now_ns,
            cell=cell_identity,
        )
        trust = authority._parse(trust_bytes)
        if (
            type(heldout_manifest_bytes) is not bytes
            or type(v2_manifest_bytes) is not bytes
            or trust.get("phase") != "held-out"
            or authority._sha(heldout_manifest_bytes)
            != trust.get("phase_manifest_sha256")
            or authority._sha(v2_manifest_bytes) != trust.get("v2_manifest_sha256")
        ):
            raise ValueError("manifest pin mismatch")
        held = authority._parse(heldout_manifest_bytes)
        req = authority._parse(request)
        try:
            cells = [
                item
                for item in held["cells"]
                if tuple(item[k] for k in ("family", "case", "load")) == cell_identity
            ]
            if (
                len(cells) != 1
                or cells[0]["qualification_sha256"] != req["qualification_sha256"]
            ):
                raise ValueError("qualification cell pin mismatch")
            qbytes = self.read(
                cell_role("qualification", *cell_identity), req["qualification_sha256"]
            )
            qual = authority._parse(qbytes)
            report = self.read(
                cell_role("calibration-report", *cell_identity),
                qual["calibration_evidence_sha256"],
            )
            manifest = self.read(
                cell_role("calibration-manifest", *cell_identity),
                qual["calibration_manifest_sha256"],
            )
            plan = None
            if qual["format"] == "release-qualification-v4":
                plan = self.read(
                    cell_role("score-plan", *cell_identity),
                    cells[0]["score_plan_sha256"],
                )
        except (KeyError, TypeError) as exc:
            raise ValueError("invalid qualification binding") from exc
        qualification.validate(
            trust_bytes=trust_bytes,
            expected_trust_sha256=expected_trust_sha256,
            expected_mode=expected_mode,
            now_ns=now_ns,
            request_bytes=request,
            owner_bytes=owner,
            custodian_bytes=custodian,
            qualification_bytes=qbytes,
            heldout_manifest_bytes=heldout_manifest_bytes,
            calibration_manifest_bytes=manifest,
            calibration_report_bytes=report,
            calibration_index_bytes=calibration_index_bytes,
            calibration_descriptor_sha256s=calibration_descriptor_sha256s,
            calibration_descriptors=calibration_descriptors,
            verified_artifact_scope=verified_artifact_scope,
            v2_manifest_bytes=v2_manifest_bytes,
            expected_cells=expected_cells,
            cell_identity=cell_identity,
            scorer=scorer,
            plan_bytes=plan,
            independent_build=independent_build,
        )

    def validate_evidence_acceptance(
        self,
        *,
        trust_bytes,
        expected_trust_sha256,
        expected_mode,
        expected_phase,
        now_ns,
        expected_original_request_sha256,
        expected_cells,
    ):
        """Resolve authenticated snapshots and validate their acceptance bindings.

        expected_cells is the independently established ordered list of cell
        identity tuples. The caller must separately audit descriptors, custody
        and the original request. Role-map
        paths and index paths may differ; neither supplies authority.
        """
        if (
            not isinstance(expected_cells, list)
            or not expected_cells
            or any(
                not isinstance(cell, tuple)
                or len(cell) != 3
                or any(not isinstance(part, str) or not part for part in cell)
                for cell in expected_cells
            )
            or len(set(expected_cells)) != len(expected_cells)
        ):
            raise ValueError("invalid expected cells")
        acceptance, owner, custodian = self.load_signed_root(
            trust_bytes,
            expected_trust_sha256,
            expected_mode=expected_mode,
            expected_phase="evidence-acceptance",
            now_ns=now_ns,
        )
        trust = authority._parse(trust_bytes)
        signed = authority._parse(acceptance)
        original = self.read("request", expected_original_request_sha256)
        manifest = self.read("phase-manifest", trust["phase_manifest_sha256"])
        index_bytes = self.read("evidence-index", signed["evidence_index_sha256"])
        parsed_manifest = authority._parse(manifest)
        index = authority._parse(index_bytes)
        try:
            actual_cells = [
                tuple(cell[k] for k in ("family", "case", "load"))
                for cell in parsed_manifest["cells"]
            ]
            entries = index["entries"]
            if (
                actual_cells != expected_cells
                or not isinstance(entries, list)
                or len(entries) != len(expected_cells)
            ):
                raise ValueError("cell coverage mismatch")
            pins = [entry["sha256"] for entry in entries]
            if len(set(pins)) != len(pins):
                raise ValueError("duplicate descriptor pin")
            descriptors = tuple(
                self.read(cell_role("evidence", *cell), pin)
                for cell, pin in zip(expected_cells, pins)
            )
            index_parent = self._entries["evidence-index"][1].split("/")[:-1]
            for entry, pin, descriptor in zip(entries, pins, descriptors):
                path = entry["path"]
                if (
                    not isinstance(path, str)
                    or not path
                    or path.startswith("/")
                    or "\\" in path
                    or "\x00" in path
                    or any(part in ("", ".", "..") for part in path.split("/"))
                ):
                    raise ValueError("invalid index descriptor path")
                locator = "/".join((*index_parent, path))
                with self._lock:
                    indexed = self._read_snapshot_locked(
                        self._directory_fd, locator, pin
                    )
                if indexed != descriptor:
                    raise ValueError("descriptor snapshots differ")
        except (KeyError, TypeError) as exc:
            raise ValueError("invalid cell or index binding") from exc
        fields = {
            "format",
            "family",
            "case",
            "load",
            "phase",
            "score_plan_sha256",
            "receipts_sha256",
            "qualification_sha256",
            "build_receipt_sha256",
            "manifest_sha256",
            "artifact_scope",
            "capture_scope",
            "attempts",
        }
        for cell, raw in zip(expected_cells, descriptors):
            descriptor = authority._parse(raw)
            if (
                not isinstance(descriptor, dict)
                or set(descriptor) != fields
                or descriptor["format"] != "release-evidence-v3"
                or tuple(descriptor[k] for k in ("family", "case", "load")) != cell
                or descriptor["phase"] != expected_phase
                or descriptor["manifest_sha256"] != trust["phase_manifest_sha256"]
                or descriptor["build_receipt_sha256"] != trust["build_receipt_sha256"]
            ):
                raise ValueError("evidence descriptor identity or pin mismatch")
        evidence_acceptance.validate(
            trust_bytes=trust_bytes,
            expected_trust_sha256=expected_trust_sha256,
            expected_mode=expected_mode,
            expected_phase=expected_phase,
            now_ns=now_ns,
            original_request_bytes=original,
            expected_original_request_sha256=expected_original_request_sha256,
            phase_manifest_bytes=manifest,
            acceptance_request_bytes=acceptance,
            owner_bytes=owner,
            custodian_bytes=custodian,
            evidence_index_bytes=index_bytes,
            descriptor_sha256s=pins,
        )
        return (
            original,
            manifest,
            acceptance,
            owner,
            custodian,
            index_bytes,
            descriptors,
        )

    def resolve_signed_network_observations(
        self,
        *,
        trust_bytes,
        expected_trust_sha256,
        expected_mode,
        expected_phase,
        now_ns,
        expected_original_request_sha256,
        expected_cells,
    ):
        """Resolve byte snapshots pinned by v4 decisions; this proves no isolation.

        The independently authenticated trust and request pins establish signed
        endorsement only. Callers must separately authenticate observation
        provenance and establish that the observed boundaries were enforced.
        """
        accepted = self.validate_evidence_acceptance(
            trust_bytes=trust_bytes,
            expected_trust_sha256=expected_trust_sha256,
            expected_mode=expected_mode,
            expected_phase=expected_phase,
            now_ns=now_ns,
            expected_original_request_sha256=expected_original_request_sha256,
            expected_cells=expected_cells,
        )
        return self._resolve_signed_network_observations(accepted, expected_cells)

    def _resolve_signed_network_observations(self, accepted, expected_cells):
        original, _, acceptance_bytes, _, _, _, descriptors = accepted
        acceptance = authority._parse(acceptance_bytes)
        if acceptance.get("format") != "release-evidence-acceptance-request-v4":
            raise ValueError("signed network observations require v4 acceptance")
        raw = self.read(
            "network-observation-index", acceptance["network_observation_index_sha256"]
        )
        index = authority._parse(raw)
        authority._fields(index, "format request_sha256 entries")
        if (
            index["format"] != "release-network-observation-index-v1"
            or index["request_sha256"] != authority._sha(original)
            or not isinstance(index["entries"], list)
        ):
            raise ValueError("invalid network observation index")
        expected = []
        for cell, descriptor in zip(expected_cells, descriptors, strict=True):
            attempts = authority._parse(descriptor).get("attempts")
            if not isinstance(attempts, list):
                raise ValueError("invalid evidence attempts")
            for attempt in attempts:
                if not isinstance(attempt, dict):
                    raise ValueError("invalid evidence attempt")
                for arm in ("fixed", "candidate"):
                    if attempt.get(arm + "_sha256") is not None:
                        expected.append(
                            (
                                *cell,
                                attempt.get("slot_id"),
                                arm,
                                attempt[arm + "_sha256"],
                            )
                        )
        entries = index["entries"]
        if (
            not expected
            or len(entries) != len(expected)
            or len(set(expected)) != len(expected)
        ):
            raise ValueError("network observation coverage mismatch")
        index_parent = self._entries["network-observation-index"][1].split("/")[:-1]
        results = {}
        for entry, identity in zip(entries, expected, strict=True):
            authority._fields(
                entry, "family case load slot_id arm capture_sha256 sha256 path"
            )
            if (
                tuple(
                    entry[k]
                    for k in (
                        "family",
                        "case",
                        "load",
                        "slot_id",
                        "arm",
                        "capture_sha256",
                    )
                )
                != identity
            ):
                raise ValueError("network observation identity mismatch")
            authority._hex(entry["sha256"])
            path = entry["path"]
            if (
                not isinstance(path, str)
                or not path
                or path.startswith("/")
                or "\\" in path
                or "\x00" in path
                or any(part in ("", ".", "..") for part in path.split("/"))
            ):
                raise ValueError("invalid network observation path")
            with self._lock:
                snapshot = self._read_snapshot_locked(
                    self._directory_fd, "/".join((*index_parent, path)), entry["sha256"]
                )
            results[identity[:-1]] = snapshot
        return results

    def verify_network_custody(
        self,
        *,
        trust_bytes,
        expected_trust_sha256,
        expected_mode,
        expected_phase,
        now_ns,
        expected_original_request_sha256,
        expected_cells,
        expected_conditions_sha256,
        expected_lab_conditions_sha256,
        trusted_custody_verifier,
    ):
        """Check signed snapshots against an independently trusted custody verifier.

        The verifier receives immutable observation bytes and their selected
        identity. It must independently authenticate their provenance and
        establish the actual boundary, host, boot and namespace; signatures or
        capture claims alone are insufficient. It returns an observation and
        independently observed scope, boot and namespace, or raises/refuses.
        The caller is responsible for authenticating the verifier itself and
        both conditions pins. No verifier or operational backend is supplied.
        """
        if not callable(trusted_custody_verifier):
            raise ValueError("independently trusted custody verifier required")
        kwargs = dict(
            trust_bytes=trust_bytes,
            expected_trust_sha256=expected_trust_sha256,
            expected_mode=expected_mode,
            expected_phase=expected_phase,
            now_ns=now_ns,
            expected_original_request_sha256=expected_original_request_sha256,
            expected_cells=expected_cells,
        )
        accepted = self.validate_evidence_acceptance(**kwargs)
        return self._verify_network_custody(
            accepted=accepted,
            trust_bytes=trust_bytes,
            expected_phase=expected_phase,
            expected_original_request_sha256=expected_original_request_sha256,
            expected_cells=expected_cells,
            expected_conditions_sha256=expected_conditions_sha256,
            expected_lab_conditions_sha256=expected_lab_conditions_sha256,
            trusted_custody_verifier=trusted_custody_verifier,
        )

    def _verify_network_custody(
        self,
        *,
        accepted,
        trust_bytes,
        expected_phase,
        expected_original_request_sha256,
        expected_cells,
        expected_conditions_sha256,
        expected_lab_conditions_sha256,
        trusted_custody_verifier,
    ):
        original, manifest, _, _, _, _, descriptors = accepted
        observations = self._resolve_signed_network_observations(
            accepted, expected_cells
        )
        trust = authority._parse(trust_bytes)
        reservation = self.read("reservation", trust["reservation_sha256"])
        conditions = self.read("reservation-conditions", expected_conditions_sha256)
        lab = self.read("lab-conditions", expected_lab_conditions_sha256)
        verified = {}
        for cell, raw in zip(expected_cells, descriptors, strict=True):
            items = {
                key[3:]: value for key, value in observations.items() if key[:3] == cell
            }
            if not items:
                raise ValueError("missing cell custody observations")
            scopes, boots, records, namespaces = [], [], {}, {}
            for key, snapshot in items.items():
                result = trusted_custody_verifier(
                    observation_bytes=snapshot,
                    cell=cell,
                    slot_id=key[0],
                    arm=key[1],
                    request_sha256=expected_original_request_sha256,
                    reservation_sha256=trust["reservation_sha256"],
                    phase=expected_phase,
                )
                if not isinstance(result, dict) or set(result) != {
                    "observation",
                    "capture_scope",
                    "boot_id",
                    "namespace_id",
                }:
                    raise ValueError(
                        "custody verifier refused or returned incomplete evidence"
                    )
                if request.canonical(authority._parse(snapshot)) != request.canonical(
                    result["observation"]
                ):
                    raise ValueError(
                        "verified observation differs from signed snapshot"
                    )
                records[key] = authority._parse(snapshot)
                scopes.append(copy.deepcopy(result["capture_scope"]))
                boots.append(copy.deepcopy(result["boot_id"]))
                namespaces[key] = copy.deepcopy(result["namespace_id"])
            if any(
                request.canonical(scope) != request.canonical(scopes[0])
                for scope in scopes
            ) or any(boot != boots[0] for boot in boots):
                raise ValueError("inconsistent observed custody scope")
            verified[cell] = capture_binding.bind(
                reservation_bytes=reservation,
                reservation_sha256=trust["reservation_sha256"],
                phase_manifest_sha256=trust["phase_manifest_sha256"],
                build_receipt_sha256=trust["build_receipt_sha256"],
                candidate_revision=trust["candidate_revision"],
                candidate_tree=trust["candidate_tree"],
                phase=expected_phase,
                evidence=authority._parse(raw),
                trusted_capture_scope=scopes[0],
                trusted_boot_id=boots[0],
                conditions_bytes=conditions,
                manifest_bytes=manifest,
                request_bytes=original,
                request_sha256=expected_original_request_sha256,
                expected_cell=cell,
                trusted_observations=records,
                trusted_namespaces=namespaces,
                lab_conditions_bytes=lab,
                expected_lab_conditions_sha256=expected_lab_conditions_sha256,
            )
        return verified

    def replay_accepted_cells(
        self,
        *,
        scorer,
        trust_bytes,
        expected_trust_sha256,
        expected_mode,
        expected_phase,
        now_ns,
        expected_original_request_sha256,
        expected_cells,
        build,
        artifact_scope,
        cell_bindings,
        expected_conditions_sha256=None,
        expected_lab_conditions_sha256=None,
        trusted_custody_verifier=None,
        population_audit=False,
    ):
        """Replay authenticated indexed cells as ordered v1 diagnostic reports.

        The caller independently establishes the ordered cells, build, artifact
        scope and each cell's capture scope, pins and resource bounds. This
        method establishes neither custody nor release eligibility. All cell
        identities, scopes, capture pins, plans, receipt bindings and ordered
        attempts are checked before capture reads. Per-cell replay checks the
        remaining receipt schema, binary roles and scope validity before that
        cell's capture reads. Metadata is reread during replay and each read
        counts against this resolver's existing total byte budget. An explicit
        population_audit returns a separate diagnostic alongside each unchanged
        replay, only after real-mode custody verification. It cannot grant
        authority, establish quality, or promote release status.
        """
        if type(population_audit) is not bool:
            raise ValueError("invalid population audit option")
        if population_audit and expected_mode != "real":
            raise ValueError("population audit requires real-mode custody")
        needs_custody = expected_mode == "real" or trusted_custody_verifier is not None
        if needs_custody and not callable(trusted_custody_verifier):
            raise ValueError("independently trusted custody verifier required")
        accepted = self.validate_evidence_acceptance(
            trust_bytes=trust_bytes,
            expected_trust_sha256=expected_trust_sha256,
            expected_mode=expected_mode,
            expected_phase=expected_phase,
            now_ns=now_ns,
            expected_original_request_sha256=expected_original_request_sha256,
            expected_cells=expected_cells,
        )
        verified_scopes = None
        if needs_custody:
            verified_scopes = self._verify_network_custody(
                accepted=accepted,
                trust_bytes=trust_bytes,
                expected_phase=expected_phase,
                expected_original_request_sha256=expected_original_request_sha256,
                expected_cells=expected_cells,
                expected_conditions_sha256=expected_conditions_sha256,
                expected_lab_conditions_sha256=expected_lab_conditions_sha256,
                trusted_custody_verifier=trusted_custody_verifier,
            )
        _, manifest_bytes, _, _, _, index_bytes, descriptors = accepted
        trust = authority._parse(trust_bytes)
        manifest = authority._parse(manifest_bytes)
        index = authority._parse(index_bytes)
        if (
            not isinstance(cell_bindings, dict)
            or set(cell_bindings) != set(expected_cells)
            or len(descriptors) != len(expected_cells)
        ):
            raise ValueError("cell binding coverage mismatch")
        fields = {
            "capture_scope",
            "capture_pins",
            "arm_binary_roles",
            "max_capture_bytes",
            "max_total_bytes",
        }
        prepared = []
        for key, cell, entry, raw in zip(
            expected_cells, manifest["cells"], index["entries"], descriptors
        ):
            binding = cell_bindings[key]
            descriptor = authority._parse(raw)
            if (
                not isinstance(binding, dict)
                or set(binding) != fields
                or descriptor["artifact_scope"] != artifact_scope
                or descriptor["capture_scope"] != binding["capture_scope"]
                or (
                    verified_scopes is not None
                    and verified_scopes[key] != binding["capture_scope"]
                )
                or descriptor["score_plan_sha256"] != cell.get("score_plan_sha256")
                or descriptor["qualification_sha256"]
                != cell.get("qualification_sha256")
                or any(
                    type(binding[n]) is not int or binding[n] < 0
                    for n in ("max_capture_bytes", "max_total_bytes")
                )
            ):
                raise ValueError("cell input binding mismatch")
            attempts = descriptor["attempts"]
            pins = binding["capture_pins"]
            if not isinstance(attempts, list) or not isinstance(pins, dict):
                raise ValueError("invalid attempt bindings")
            expected_pins = {}
            for attempt in attempts:
                if (
                    not isinstance(attempt, dict)
                    or set(attempt)
                    != {
                        "slot_id",
                        "order",
                        "descriptor_sha256",
                        "fixed_sha256",
                        "candidate_sha256",
                    }
                    or not isinstance(attempt["slot_id"], str)
                    or not attempt["slot_id"]
                ):
                    raise ValueError("invalid attempt")
                for arm in ("fixed", "candidate"):
                    pin_key = (attempt["slot_id"], arm)
                    pin = attempt[arm + "_sha256"]
                    if pin_key in expected_pins or (
                        pin is not None
                        and (not isinstance(pin, str) or not _DIGEST.fullmatch(pin))
                    ):
                        raise ValueError("invalid attempt pin")
                    expected_pins[pin_key] = pin
            if pins != expected_pins:
                raise ValueError("capture pin coverage or binding mismatch")
            plan_bytes, receipts_bytes = self.resolve_replay_inputs(
                scorer=scorer,
                descriptor_bytes=raw,
                cell=cell,
                phase=expected_phase,
                expected_cell=key,
                manifest_sha256=trust["phase_manifest_sha256"],
                build=build,
                synthetic_test=expected_mode == "synthetic",
            )
            plan = scoring.validate_score_plan(
                scorer,
                plan_bytes,
                cell["score_plan_sha256"],
                cell,
                expected_phase,
                key,
                build,
                synthetic_test=expected_mode == "synthetic",
            )
            receipts = scorer.decode_json(receipts_bytes)
            reasons = scoring.validate_evidence(
                descriptor,
                cell,
                expected_phase,
                trust["phase_manifest_sha256"],
                cell["score_plan_sha256"],
                descriptor["receipts_sha256"],
                trust["build_receipt_sha256"],
                plan,
                receipts,
                artifact_scope,
                binding["capture_scope"],
            )
            if reasons:
                raise ValueError("invalid cell evidence: " + "; ".join(reasons))
            prepared.append((key, cell, entry["sha256"], raw, binding, plan))
        reports = {
            key: self.replay_cell(
                scorer=scorer,
                descriptor_bytes=raw,
                descriptor_sha256=pin,
                cell=cell,
                phase=expected_phase,
                expected_cell=key,
                manifest_sha256=trust["phase_manifest_sha256"],
                build_receipt_sha256=trust["build_receipt_sha256"],
                build=build,
                artifact_scope=artifact_scope,
                synthetic_test=expected_mode == "synthetic",
                **binding,
            )
            for key, cell, pin, raw, binding, plan in prepared
        }
        if not population_audit:
            return reports
        import metric_registry

        return {
            key: {
                "replay": reports[key],
                "population_audit": metric_registry.audit_cell_populations(
                    scorer, plan, reports[key]
                ),
            }
            for key, cell, pin, raw, binding, plan in prepared
        }
