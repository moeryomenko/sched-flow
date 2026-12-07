"""Resolve v2 build receipts on the independently trusted inspection host.

This adapter establishes static consistency only; it does not attest execution.
The caller authenticates all pins and supplies a trusted, already imported v2
preflight module and its trusted checkout. Do not load either from the bundle.
"""

import hashlib
import json
import re
from pathlib import Path


def _digest(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def _pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate JSON member")
        result[key] = value
    return result


def _parse(data):
    if not isinstance(data, bytes):
        raise ValueError("receipt must be exact bytes")
    try:
        return json.loads(
            data.decode("utf-8"),
            object_pairs_hook=_pairs,
            parse_constant=lambda _: (_ for _ in ()).throw(
                ValueError("non-finite number")
            ),
        )
    except (UnicodeError, json.JSONDecodeError) as error:
        raise ValueError("invalid receipt JSON") from error


def _pinned(data, pin, label):
    if (
        not _digest(pin)
        or not isinstance(data, bytes)
        or hashlib.sha256(data).hexdigest() != pin
    ):
        raise ValueError(f"{label} pin mismatch")


def validate_build_receipt(
    receipt_bytes,
    receipt_pin,
    v2_manifest_bytes,
    v2_manifest_pin,
    spec_bytes,
    spec_pin,
    phase_manifest,
    artifact_scope,
    *,
    trusted_preflight,
    trusted_checkout,
):
    """Validate exact independently pinned bytes and inspect on a trusted host.

    trusted_preflight must be the independently verified frozen v2 module from
    the trusted inspection host, not a module or path supplied by a capture.
    Its imported dependencies, checkout, tools, and host environment must also
    be trusted. Its validate_freeze performs the v2 static inspection and
    rehash; artifact paths are interpreted only on that host. Exceptions fail
    closed. The caller must independently authenticate the phase manifest and
    artifact scope; their matching claims alone do not authenticate execution.
    """
    _pinned(receipt_bytes, receipt_pin, "build receipt")
    _pinned(v2_manifest_bytes, v2_manifest_pin, "v2 manifest")
    _pinned(spec_bytes, spec_pin, "spec")
    receipt = _parse(receipt_bytes)
    if not isinstance(receipt, dict) or set(receipt) != {
        "revision",
        "tree",
        "manifest_sha256",
        "files",
    }:
        raise ValueError("invalid build receipt fields")
    files = receipt["files"]
    binaries = set(trusted_preflight.BINARIES)
    libraries = set(trusted_preflight.LIBRARIES)
    expected = (
        binaries
        | libraries
        | {"features.json", "toolchain.json", "build-record", "frozen-spec"}
    )
    if not isinstance(files, dict) or set(files) != expected:
        raise ValueError("invalid build receipt roles")
    for item in files.values():
        if (
            not isinstance(item, dict)
            or set(item) != {"path", "sha256"}
            or not isinstance(item["path"], str)
            or not item["path"]
            or not _digest(item["sha256"])
        ):
            raise ValueError("invalid build receipt entry")
    if (
        not isinstance(phase_manifest, dict)
        or phase_manifest.get("v2_manifest_sha256") != v2_manifest_pin
        or phase_manifest.get("spec_sha256") != spec_pin
        or receipt["manifest_sha256"] != v2_manifest_pin
        or files["frozen-spec"]["sha256"] != spec_pin
    ):
        raise ValueError("manifest or spec binding mismatch")
    if (
        not isinstance(artifact_scope, dict)
        or set(artifact_scope) != {"revision", "tree", "binaries", "dependencies"}
        or any(
            not isinstance(receipt[key], str)
            or re.fullmatch(r"(?:[0-9a-f]{40}|[0-9a-f]{64})", receipt[key]) is None
            for key in ("revision", "tree")
        )
        or any(
            receipt[key] != phase_manifest.get("candidate_" + key)
            or receipt[key] != artifact_scope[key]
            for key in ("revision", "tree")
        )
        or artifact_scope["binaries"] != {key: files[key]["sha256"] for key in binaries}
        or artifact_scope["dependencies"]
        != {key: files[key]["sha256"] for key in libraries}
    ):
        raise ValueError("candidate or artifact scope mismatch")
    # The v2 verifier loads its own manifest. Bind those bytes to the independent pin.
    _pinned(
        Path(trusted_preflight.MANIFEST).read_bytes(),
        v2_manifest_pin,
        "host v2 manifest",
    )
    trusted_preflight.validate_freeze(receipt, Path(trusted_checkout), v2_manifest_pin)
    _pinned(
        Path(trusted_preflight.MANIFEST).read_bytes(),
        v2_manifest_pin,
        "host v2 manifest",
    )
    return receipt
