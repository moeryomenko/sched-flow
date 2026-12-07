"""Offline validation of independently pinned release authority records."""

import hashlib
import json
import re
import subprocess
import tempfile
from pathlib import Path


class InvalidAuthority(ValueError):
    """The supplied records cannot establish offline authority."""


def _fail(message):
    raise InvalidAuthority(message)


def _object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            _fail("duplicate JSON member")
        result[key] = value
    return result


def _parse(raw):
    if not isinstance(raw, bytes):
        _fail("record must be bytes")
    try:
        return json.loads(
            raw.decode("utf-8"),
            object_pairs_hook=_object,
            parse_constant=lambda _: _fail("non-finite number"),
        )
    except (UnicodeError, ValueError, RecursionError) as exc:
        raise InvalidAuthority("invalid JSON") from exc


def _fields(value, fields):
    if not isinstance(value, dict) or set(value) != set(fields.split()):
        _fail("unexpected record members")


def _hex(value, lengths=(64,)):
    if (
        not isinstance(value, str)
        or len(value) not in lengths
        or not re.fullmatch(r"[0-9a-f]+", value)
    ):
        _fail("invalid lowercase hex")


def _id(value):
    if not isinstance(value, str) or not re.fullmatch(
        r"[a-z0-9][a-z0-9-]{0,127}", value
    ):
        _fail("invalid identifier")


def _text(value):
    if not isinstance(value, str) or not value:
        _fail("invalid text")


def _integer(value):
    if type(value) is not int or value < 0:
        _fail("invalid time")


def _sha(raw):
    return hashlib.sha256(raw).hexdigest()


def _verify(key, signature, payload):
    # DER SubjectPublicKeyInfo prefix for RFC 8410 Ed25519 public keys.
    with tempfile.TemporaryDirectory(prefix="release-authority-") as temp:
        root = Path(temp)
        (root / "key").write_bytes(bytes.fromhex("302a300506032b6570032100" + key))
        (root / "sig").write_bytes(bytes.fromhex(signature))
        (root / "message").write_bytes(payload)
        try:
            result = subprocess.run(
                [
                    "/usr/bin/openssl",
                    "pkeyutl",
                    "-verify",
                    "-pubin",
                    "-inkey",
                    str(root / "key"),
                    "-keyform",
                    "DER",
                    "-rawin",
                    "-in",
                    str(root / "message"),
                    "-sigfile",
                    str(root / "sig"),
                ],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=10,
                check=False,
                env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            raise InvalidAuthority("OpenSSL verifier unavailable") from exc
        if result.returncode != 0:
            _fail("signature verification failed or backend unavailable")


def validate_authority(
    trust_bytes,
    expected_trust_sha256,
    request_bytes,
    owner_bytes,
    custodian_bytes,
    *,
    expected_mode,
    expected_phase,
    now_ns
):
    """Validate byte records; return no dispatch capability. Raises on failure.

    expected pin, mode, phase and clock must come from an independent trusted
    caller. This function does not validate reservation, store or evidence.
    """
    _hex(expected_trust_sha256)
    if not isinstance(trust_bytes, bytes) or _sha(trust_bytes) != expected_trust_sha256:
        _fail("trust pin mismatch")
    if expected_mode not in ("real", "synthetic") or expected_phase not in (
        "calibration",
        "held-out",
        "qualification",
        "evidence-acceptance",
    ):
        _fail("invalid expected mode or phase")
    _integer(now_ns)
    trust = _parse(trust_bytes)
    _fields(
        trust,
        "format mode store_id owner_key_id owner_public_key custodian_key_id custodian_public_key candidate_revision candidate_tree v2_manifest_sha256 v2_preflight_sha256 phase phase_manifest_sha256 build_receipt_sha256 reservation_sha256",
    )
    if trust["format"] != "release-trust-v3" or trust["mode"] != expected_mode:
        _fail("trust format or mode mismatch")
    _id(trust["store_id"])
    if trust["phase"] not in ("calibration", "held-out"):
        _fail("invalid trust phase")
    if (
        expected_phase in ("calibration", "held-out")
        and trust["phase"] != expected_phase
    ):
        _fail("trust phase mismatch")
    for field in ("candidate_revision", "candidate_tree"):
        _hex(trust[field], (40, 64))
    for field in (
        "v2_manifest_sha256",
        "v2_preflight_sha256",
        "phase_manifest_sha256",
        "build_receipt_sha256",
        "reservation_sha256",
    ):
        _hex(trust[field])
    for role in ("owner", "custodian"):
        _hex(trust[role + "_public_key"])
        _hex(trust[role + "_key_id"])
        if _sha(bytes.fromhex(trust[role + "_public_key"])) != trust[role + "_key_id"]:
            _fail("key ID mismatch")
    if trust["owner_public_key"] == trust["custodian_public_key"]:
        _fail("keys must be distinct")
    request = _parse(request_bytes)
    if expected_phase in ("calibration", "held-out"):
        _fields(
            request,
            "format phase store_id manifest_sha256 build_receipt_sha256 reservation_sha256 cohort_commitment_sha256 score_plan_sha256 evidence_index_sha256 attempts",
        )
        if (
            request["format"] != "release-request-v3"
            or request["phase"] != expected_phase
            or request["evidence_index_sha256"] is not None
        ):
            _fail("request phase or format mismatch")
        for field in (
            "manifest_sha256",
            "build_receipt_sha256",
            "reservation_sha256",
            "cohort_commitment_sha256",
            "score_plan_sha256",
        ):
            _hex(request[field])
        if any(
            request[a] != trust[b]
            for a, b in (
                ("manifest_sha256", "phase_manifest_sha256"),
                ("build_receipt_sha256", "build_receipt_sha256"),
                ("reservation_sha256", "reservation_sha256"),
            )
        ):
            _fail("request trust binding mismatch")
        if not isinstance(request["attempts"], list) or not request["attempts"]:
            _fail("missing attempts")
        seen = set()
        for attempt in request["attempts"]:
            _fields(
                attempt,
                "family case load slot_id order descriptor_sha256 effective_block_sha256 arms",
            )
            for field in ("family", "slot_id", "order"):
                _id(attempt[field])
            for field in ("case", "load"):
                _text(attempt[field])
            _hex(attempt["descriptor_sha256"])
            blocks = attempt["effective_block_sha256"]
            if not isinstance(blocks, list) or not blocks:
                _fail("missing effective blocks")
            for block in blocks:
                _hex(block)
            arms = attempt["arms"]
            if arms not in (["fixed", "candidate"], ["candidate", "fixed"]):
                _fail("invalid arms")
            if attempt["order"] != arms[0] + "-first":
                _fail("order mismatch")
            identity = tuple(attempt[k] for k in ("family", "case", "load", "slot_id"))
            if identity in seen:
                _fail("duplicate attempt")
            seen.add(identity)
    elif expected_phase == "qualification":
        _fields(
            request,
            "format qualification_sha256 candidate_revision candidate_tree store_id",
        )
        if request["format"] != "release-qualification-request-v3":
            _fail("request format mismatch")
        _hex(request["qualification_sha256"])
        if (
            request["candidate_revision"] != trust["candidate_revision"]
            or request["candidate_tree"] != trust["candidate_tree"]
        ):
            _fail("candidate mismatch")
    else:
        if request.get("format") == "release-evidence-acceptance-request-v4":
            _fields(
                request,
                "format request_sha256 evidence_index_sha256 network_observation_index_sha256 store_id",
            )
            _hex(request["network_observation_index_sha256"])
        else:
            _fields(request, "format request_sha256 evidence_index_sha256 store_id")
            if request["format"] != "release-evidence-acceptance-request-v3":
                _fail("request format mismatch")
        _hex(request["request_sha256"])
        _hex(request["evidence_index_sha256"])
    if request["store_id"] != trust["store_id"]:
        _fail("store mismatch")
    for role, raw in (("owner", owner_bytes), ("custodian", custodian_bytes)):
        decision = _parse(raw)
        _fields(decision, "format role key_id payload signature")
        if (
            decision["format"] != "release-decision-v3"
            or decision["role"] != role
            or decision["key_id"] != trust[role + "_key_id"]
        ):
            _fail("decision identity mismatch")
        _hex(decision["signature"], (128,))
        payload = decision["payload"]
        _fields(
            payload,
            "format decision_id role action phase request_sha256 store_id not_before_ns expires_ns",
        )
        _id(payload["decision_id"])
        _integer(payload["not_before_ns"])
        _integer(payload["expires_ns"])
        if (
            payload["format"] != "release-decision-payload-v3"
            or payload["role"] != role
            or payload["action"] != "allow"
            or payload["phase"] != expected_phase
            or payload["store_id"] != trust["store_id"]
            or payload["request_sha256"] != _sha(request_bytes)
            or not payload["not_before_ns"] <= now_ns < payload["expires_ns"]
        ):
            _fail("decision binding or time mismatch")
        canonical = json.dumps(
            payload, sort_keys=True, separators=(",", ":"), allow_nan=False
        ).encode("ascii")
        _verify(trust[role + "_public_key"], decision["signature"], canonical)
