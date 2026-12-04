"""Private, synthetic-only paired replay custody on Linux."""

import argparse
import hashlib
import json
import os
import re
import signal
import sqlite3
import stat
import sys
import time
from collections.abc import Iterator, Mapping
from contextlib import closing, contextmanager
from dataclasses import dataclass, replace
from fcntl import LOCK_EX, LOCK_NB, flock
from pathlib import Path
from types import MappingProxyType

from fake_capture import (
    INVALID_CAPTURE_ERRORS,
    UnsupportedAdapter,
    canonical_bytes,
    capture,
    synthetic_plan,
    validate_ledgers,
)

SCHEMA = "cohort-handoff-mock-v1"
MAX_FILE_BYTES = 1024 * 1024
ARTIFACTS = ("fixed_binary", "candidate_binary", "manifest", "reservation")
BINDING_KEYS = {
    "candidate_revision",
    "cohort_id",
    "cohort_sha256",
    "reservation_id",
} | {f"{artifact}_sha256" for artifact in ARTIFACTS}

# Each planned input is reserved globally before dispatch, including unused reserves.
DATABASE_SCHEMA = """
BEGIN IMMEDIATE;
CREATE TABLE custody_store (store_id TEXT PRIMARY KEY);
INSERT INTO custody_store VALUES (lower(hex(randomblob(16))));
CREATE TABLE claims (
    plan_sha256 TEXT PRIMARY KEY,
    cohort_id TEXT UNIQUE NOT NULL,
    cohort_sha256 TEXT UNIQUE NOT NULL,
    plan_json TEXT NOT NULL,
    status TEXT NOT NULL
);
CREATE TABLE attempts (
    input_id TEXT PRIMARY KEY,
    input_sha256 TEXT UNIQUE NOT NULL,
    plan_sha256 TEXT NOT NULL REFERENCES claims,
    group_index INTEGER NOT NULL,
    pair_index INTEGER NOT NULL,
    attempt_index INTEGER NOT NULL,
    status TEXT NOT NULL
);
CREATE TABLE arms (
    sequence INTEGER PRIMARY KEY,
    input_id TEXT NOT NULL REFERENCES attempts,
    arm TEXT NOT NULL,
    status TEXT NOT NULL,
    UNIQUE (input_id, arm)
);
PRAGMA user_version = 1;
COMMIT;
"""


class Refused(Exception):
    """A fixed diagnostic safe to print without private data."""


@dataclass(frozen=True)
class InputPin:
    input_id: str
    input_sha256: str


@dataclass(frozen=True)
class Pair:
    group_index: int
    pair_index: int
    case_id: str
    load_id: str
    match_sha256: str
    inputs: tuple[InputPin, ...]


@dataclass(frozen=True)
class Invocation:
    binding: Mapping[str, str]
    plan_sha256: str
    pair: Pair
    attempt_index: int
    arm: str


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _private_fd(
    parent_fd: int | None, path: Path | str, *, directory: bool = False
) -> int:
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
    if directory:
        flags |= os.O_DIRECTORY
    fd = os.open(path, flags, dir_fd=parent_fd)
    info = os.fstat(fd)
    expected_mode = stat.S_IFDIR | 0o700 if directory else stat.S_IFREG | 0o600
    if (
        info.st_uid != os.geteuid()
        or info.st_mode != expected_mode
        or (not directory and info.st_nlink != 1)
    ):
        os.close(fd)
        raise Refused("custody paths must be owner-only")
    return fd


@contextmanager
def _private_directory(path: Path) -> Iterator[int]:
    if not path.is_absolute():
        raise Refused("directory paths must be absolute")
    fd = _private_fd(None, path, directory=True)
    try:
        yield fd
    finally:
        os.close(fd)


def _read_private(parent_fd: int, name: str) -> bytes:
    with os.fdopen(_private_fd(parent_fd, name), "rb") as source:
        data = source.read(MAX_FILE_BYTES + 1)
    if len(data) > MAX_FILE_BYTES:
        raise Refused("mock file exceeds size limit")
    return data


def _json(data: bytes) -> object:
    def unique_keys(items):
        result = dict(items)
        if len(result) != len(items):
            raise Refused("duplicate JSON key")
        return result

    return json.loads(data.decode("utf-8"), object_pairs_hook=unique_keys)


def _fields(value: object, keys: set[str]) -> dict:
    if not isinstance(value, dict) or value.keys() != keys:
        raise Refused("invalid mock record fields")
    return value


def _token(value: object, pattern: str) -> str:
    if not isinstance(value, str) or not re.fullmatch(pattern, value):
        raise Refused("invalid mock record token")
    return value


def _digest(value: object) -> str:
    return _token(value, "[a-f0-9]{64}")


def _mock_id(value: object) -> str:
    return _token(value, "mock-[a-z0-9][a-z0-9-]{0,62}")


def _pairs(groups: object) -> tuple[Pair, ...]:
    if not isinstance(groups, list) or not groups:
        raise Refused("missing mock case/load groups")
    pairs = []
    seen_groups = set()
    for group_index, value in enumerate(groups):
        group = _fields(value, {"case_id", "load_id", "match_sha256", "pairs"})
        case_id = _mock_id(group["case_id"])
        load_id = _mock_id(group["load_id"])
        match = _digest(group["match_sha256"])
        if (case_id, load_id) in seen_groups:
            raise Refused("duplicate mock case/load group")
        seen_groups.add((case_id, load_id))
        if not isinstance(group["pairs"], list) or len(group["pairs"]) < 5:
            raise Refused("each case/load needs at least five mock pairs")
        for pair_index, value in enumerate(group["pairs"]):
            slot = _fields(value, {"primary", "reserves"})
            if not isinstance(slot["reserves"], list):
                raise Refused("invalid mock reserve list")
            inputs = []
            for value in (slot["primary"], *slot["reserves"]):
                item = _fields(value, {"input_id", "input_sha256"})
                inputs.append(
                    InputPin(_mock_id(item["input_id"]), _digest(item["input_sha256"]))
                )
            pairs.append(
                Pair(group_index, pair_index, case_id, load_id, match, tuple(inputs))
            )
    return tuple(pairs)


def _validate(
    bundle: Path, pins: Path, store_id: str
) -> tuple[bytes, Mapping[str, str], tuple[Pair, ...]]:
    with (
        _private_directory(pins.parent) as pins_fd,
        _private_directory(bundle) as bundle_fd,
    ):
        expected = _fields(
            _json(_read_private(pins_fd, pins.name)),
            {"store_id", "plan_sha256", "binding"},
        )
        if expected["store_id"] != store_id:
            raise Refused("mock custody store pin mismatch")
        data = _read_private(bundle_fd, "plan.json")
        if _digest(expected["plan_sha256"]) != _sha256(data):
            raise Refused("mock plan pin mismatch")
        plan = _fields(_json(data), {"schema", "binding", "groups"})
        if plan["schema"] != SCHEMA:
            raise Refused("only synthetic mock plans are supported")
        binding = _fields(plan["binding"], BINDING_KEYS)
        if binding != expected["binding"]:
            raise Refused("mock binding pin mismatch")
        _token(binding["candidate_revision"], "[a-f0-9]{40}|[a-f0-9]{64}")
        _mock_id(binding["cohort_id"])
        _mock_id(binding["reservation_id"])
        pairs = _pairs(plan["groups"])
        groups_json = json.dumps(
            plan["groups"], sort_keys=True, separators=(",", ":")
        ).encode()
        if _digest(binding["cohort_sha256"]) != _sha256(groups_json):
            raise Refused("mock cohort pin mismatch")
        for artifact in ARTIFACTS:
            if _digest(binding[f"{artifact}_sha256"]) != _sha256(
                _read_private(bundle_fd, f"{artifact}.mock")
            ):
                raise Refused("mock artifact pin mismatch")
    return data, MappingProxyType(binding), pairs


class MockDriver:
    """Simulate an arm outcome without opening input or launching a process."""

    def __init__(self, args: argparse.Namespace):
        self.invalid_all = args.mock_invalid_all
        self.invalid_at = args.mock_invalid_at
        self.pause_at = args.mock_pause_at
        self.calls = 0

    def __call__(self, _invocation: Invocation) -> str:
        self.calls += 1
        if self.calls == self.pause_at:
            # SIGINT/SIGTERM end the process; SIGKILL is also used in tests.
            while True:
                signal.pause()
        if self.invalid_all or self.calls == self.invalid_at:
            return "invalid"
        return "valid"


def _run_pair(
    db: sqlite3.Connection, invocation: Invocation, driver: MockDriver
) -> bool:
    input_id = invocation.pair.inputs[invocation.attempt_index].input_id
    first = invocation.arm
    second = "candidate" if first == "fixed" else "fixed"
    valid = True
    for arm in (first, second):
        with db:
            if arm == first:
                db.execute(
                    "UPDATE attempts SET status = 'started' WHERE input_id = ?",
                    (input_id,),
                )
            db.execute(
                "INSERT INTO arms (input_id, arm, status) VALUES (?, ?, 'started')",
                (input_id, arm),
            )
        outcome = driver(replace(invocation, arm=arm))
        valid = valid and outcome == "valid"
        with db:
            db.execute(
                "UPDATE arms SET status = ? WHERE input_id = ? AND arm = ?",
                (outcome, input_id, arm),
            )
            if arm == second:
                db.execute(
                    "UPDATE attempts SET status = ? WHERE input_id = ?",
                    ("valid" if valid else "invalid", input_id),
                )
    return valid


def _store_id(db: sqlite3.Connection) -> str:
    store = db.execute("SELECT store_id FROM custody_store").fetchall()
    if len(store) != 1:
        raise Refused("invalid mock custody store identity")
    return _token(store[0][0], "[a-f0-9]{32}")


def _claim(db, data, cohort_id, cohort_sha, pairs, *, effective_blocks=None):
    plan_sha = _sha256(data)
    try:
        with db:
            db.execute(
                "INSERT INTO claims VALUES (?, ?, ?, ?, 'active')",
                (plan_sha, cohort_id, cohort_sha, data.decode()),
            )
            db.executemany(
                "INSERT INTO attempts VALUES (?, ?, ?, ?, ?, ?, 'unstarted')",
                (
                    (pin.input_id, pin.input_sha256, plan_sha, group, pair, attempt)
                    for group, pair, attempt, pin in pairs
                ),
            )
            if effective_blocks is not None:
                # Additive extension to v1; all existing claim rows and uniqueness
                # constraints remain authoritative for both workflows.
                db.execute(
                    "CREATE TABLE IF NOT EXISTS fake_effective_blocks ("
                    "block_sha256 TEXT PRIMARY KEY NOT NULL, "
                    "input_id TEXT NOT NULL REFERENCES attempts)"
                )
                db.executemany(
                    "INSERT INTO fake_effective_blocks VALUES (?, ?)",
                    (
                        (digest, input_id)
                        for input_id, digests in effective_blocks.items()
                        for digest in digests
                    ),
                )
                db.execute(
                    "CREATE TABLE IF NOT EXISTS fake_arms ("
                    "sequence INTEGER PRIMARY KEY REFERENCES arms, "
                    "dispatch_json TEXT NOT NULL, capture_sha256 TEXT)"
                )
    except sqlite3.IntegrityError as exc:
        raise Refused(
            "cohort or input is already claimed, or the plan repeats input"
        ) from exc
    return plan_sha


def _run(db: sqlite3.Connection, args: argparse.Namespace) -> None:
    data, binding, pairs = _validate(args.bundle, args.pins, _store_id(db))
    plan_sha = _sha256(data)
    if args.operation == "run-mock":
        _claim(
            db,
            data,
            binding["cohort_id"],
            binding["cohort_sha256"],
            (
                (pair.group_index, pair.pair_index, attempt, pin)
                for pair in pairs
                for attempt, pin in enumerate(pair.inputs)
            ),
        )
    else:
        claim = db.execute(
            "SELECT status FROM claims WHERE plan_sha256 = ?", (plan_sha,)
        ).fetchone()
        if claim != ("active",):
            raise Refused("no resumable claim matches these pins")
        with db:
            db.execute(
                "UPDATE arms SET status = 'interrupted' WHERE status = 'started'"
                " AND input_id IN (SELECT input_id FROM attempts WHERE plan_sha256 = ?)",
                (plan_sha,),
            )
            db.execute(
                "UPDATE attempts SET status = 'interrupted'"
                " WHERE status = 'started' AND plan_sha256 = ?",
                (plan_sha,),
            )

    statuses = dict(
        db.execute(
            "SELECT input_id, status FROM attempts WHERE plan_sha256 = ?", (plan_sha,)
        )
    )
    driver = MockDriver(args)
    for pair in pairs:
        first = "fixed" if pair.pair_index % 2 == 0 else "candidate"
        for index, pin in enumerate(pair.inputs):
            status = statuses[pin.input_id]
            if status == "valid":
                break
            if status == "unstarted" and _run_pair(
                db, Invocation(binding, plan_sha, pair, index, first), driver
            ):
                break
        else:
            with db:
                db.execute(
                    "UPDATE claims SET status = 'exhausted' WHERE plan_sha256 = ?",
                    (plan_sha,),
                )
            raise Refused("mock pair exhausted its predeclared inputs")
    with db:
        db.execute(
            "UPDATE claims SET status = 'complete' WHERE plan_sha256 = ?", (plan_sha,)
        )


def _fake_reservation(bundle_fd, request):
    data = _read_private(bundle_fd, "reservation.mock")
    if _sha256(data) != _digest(request["reservation_sha256"]):
        raise Refused("fake reservation pin mismatch")
    reservation = _fields(_json(data), {"format", "id", "not_before_ns", "expires_ns"})
    if (
        reservation["format"] != "cohort-fake-reservation-v1"
        or _mock_id(reservation["id"]) != request["reservation_id"]
    ):
        raise Refused("invalid fake reservation")
    start, end = reservation["not_before_ns"], reservation["expires_ns"]
    if (
        type(start) is not int
        or type(end) is not int
        or not 0 <= start <= time.time_ns() < end < 2**63
    ):
        raise Refused("fake reservation is not current")
    return reservation


def _prepare_fake(bundle_fd, authority, store_id):
    # Check separate authorization before reading any plan or ledger.
    if (
        authority["format"] != "cohort-fake-owner-authorization-v1"
        or authority["store_id"] != store_id
    ):
        raise Refused("fake owner authorization does not match the store")
    data = _read_private(bundle_fd, "dispatch.json")
    if _digest(authority["request_sha256"]) != _sha256(data):
        raise Refused("fake owner authorization does not match the request")
    request = _fields(
        _json(data),
        {
            "format",
            "cohort_id",
            "reservation_id",
            "reservation_sha256",
            "build_sha256",
            "score_plan_sha256",
            "trace_loss_arm",
        },
    )
    if request["format"] != "cohort-fake-dispatch-v1":
        raise Refused("only synthetic dispatch requests are supported")
    _mock_id(request["cohort_id"])
    reservation = _fake_reservation(bundle_fd, request)
    build_data = _read_private(bundle_fd, "build.mock")
    if _sha256(build_data) != _digest(request["build_sha256"]):
        raise Refused("fake build pin mismatch")
    build = _fields(
        _json(build_data),
        {
            "format",
            "revision",
            "tree",
            "manifest_sha256",
            "fixed_binary_sha256",
            "candidate_binary_sha256",
        },
    )
    if build["format"] != "cohort-fake-build-v1":
        raise Refused("only synthetic build identities are supported")
    for field in ("revision", "tree"):
        _token(build[field], "[a-f0-9]{40}|[a-f0-9]{64}")
    if build["fixed_binary_sha256"] != build["candidate_binary_sha256"]:
        raise Refused("fake policy arms must use the same build")
    for artifact, marker in (
        ("manifest", b"fake-manifest:"),
        ("fixed_binary", b"fake-binary:"),
        ("candidate_binary", b"fake-binary:"),
    ):
        stand_in = _read_private(bundle_fd, f"{artifact}.mock")
        if _sha256(stand_in) != _digest(
            build[f"{artifact}_sha256"]
        ) or not re.fullmatch(marker + rb"mock-[a-z0-9][a-z0-9-]{0,62}\n", stand_in):
            raise Refused("fake build artifact mismatch")
    plan_data = _read_private(bundle_fd, "score-plan.json")
    if _sha256(plan_data) != _digest(request["score_plan_sha256"]):
        raise Refused("fake score plan pin mismatch")
    try:
        plan = synthetic_plan(plan_data)
        loss = request["trace_loss_arm"]
        # A reserve can only run after the single injected loss is spent.
        primary_arms = 2 * len(plan["primary"])
        if loss is not None and (
            type(loss) is not int or not 1 <= loss <= primary_arms
        ):
            raise Refused("fake trace-loss selector must name a primary arm")
    except UnsupportedAdapter as exc:
        raise Refused("only synthetic blocks are supported") from exc
    except INVALID_CAPTURE_ERRORS as exc:
        raise Refused("invalid frozen synthetic score plan") from exc
    ledgers = _json(_read_private(bundle_fd, "ledgers.json"))
    try:
        blocks = validate_ledgers(plan, ledgers)
    except INVALID_CAPTURE_ERRORS as exc:
        raise Refused("invalid ordered ledger or duplicate effective block") from exc
    return data, request, build, reservation, plan, ledgers, blocks


def _capture_fake_pair(
    db,
    store_fd,
    bundle_fd,
    args,
    request,
    base,
    slot,
    ledgers,
    ordinal,
    calls,
    *,
    replaces=None,
):
    input_id = slot["id"]
    first = slot["order"].removesuffix("-first")
    second = "fixed" if first == "candidate" else "candidate"
    receipt = {"order": slot["order"]}
    valid = True
    for position, arm in enumerate((first, second)):
        _fake_reservation(bundle_fd, request)
        calls += 1
        with db:
            if position == 0:
                db.execute(
                    "UPDATE attempts SET status = 'started' WHERE input_id = ?",
                    (input_id,),
                )
            sequence = db.execute(
                "INSERT INTO arms (input_id, arm, status) VALUES (?, ?, 'started')",
                (input_id, arm),
            ).lastrowid
            provenance = base | {
                "arm": arm,
                "arm_position": position,
                "sequence": sequence,
                "dispatch_ordinal": calls,
                "input_id": input_id,
                "attempt_index": int(replaces is not None),
                "descriptor_sha256": slot["ledger_sha256"],
                "effective_work_sha256": slot["arm_descriptor"][
                    "effective_work_sha256"
                ],
                "plan_slot_ordinal": ordinal,
                "order": slot["order"],
                "replaces": replaces,
            }
            db.execute(
                "INSERT INTO fake_arms VALUES (?, ?, NULL)",
                (sequence, canonical_bytes(provenance).decode("ascii")),
            )
        # A committed row always precedes the model, including interruption here.
        if calls == args.pause_at:
            signal.raise_signal(signal.SIGSTOP)
        _fake_reservation(bundle_fd, request)
        loss = request["trace_loss_arm"] == calls
        try:
            payload = capture(slot, ledgers, provenance, trace_loss=loss)
        except ValueError as exc:
            raise Refused("fake capture exceeds the scorer's record bounds") from exc
        name = f"fake-{base['request_sha256']}-{sequence}.ndjson"
        fd = os.open(name, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600, dir_fd=store_fd)
        with os.fdopen(fd, "wb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        os.fsync(store_fd)
        digest = _sha256(payload)
        valid = valid and not loss
        with db:
            db.execute(
                "UPDATE fake_arms SET capture_sha256 = ? WHERE sequence = ?",
                (digest, sequence),
            )
            db.execute(
                "UPDATE arms SET status = ? WHERE sequence = ?",
                ("invalid" if loss else "valid", sequence),
            )
            if position == 1:
                db.execute(
                    "UPDATE attempts SET status = ? WHERE input_id = ?",
                    ("valid" if valid else "invalid", input_id),
                )
        receipt[arm] = {"path": str(args.store / name), "sha256": digest}
    return valid, receipt, calls


def _dispatch_fake(db, store_fd, args):
    store_id = _store_id(db)
    if args.authorization.name != "authorization.json":
        raise Refused("fake owner authorization must be named authorization.json")
    with (
        _private_directory(args.authorization.parent) as owner_fd,
        _private_directory(args.bundle) as bundle_fd,
    ):
        if os.path.samestat(os.fstat(owner_fd), os.fstat(bundle_fd)):
            raise Refused("fake owner authorization requires a separate directory")
        authority_data = _read_private(owner_fd, args.authorization.name)
        authority = _fields(
            _json(authority_data),
            {"format", "store_id", "request_sha256"},
        )
        data, request, build, reservation, plan, ledgers, blocks = _prepare_fake(
            bundle_fd, authority, store_id
        )
        ordered = [*plan["primary"], *plan["reserve"]]
        primary_count = len(plan["primary"])
        request_sha = _claim(
            db,
            data,
            request["cohort_id"],
            request["score_plan_sha256"],
            (
                (
                    0,
                    index,
                    int(index >= primary_count),
                    InputPin(
                        slot["id"], slot["arm_descriptor"]["effective_work_sha256"]
                    ),
                )
                for index, slot in enumerate(ordered)
            ),
            effective_blocks=blocks,
        )
        base = {
            "format": "cohort-fake-capture-provenance-v1",
            "store_id": store_id,
            "authorization": "synthetic-only",
            "authorization_sha256": _sha256(authority_data),
            "request_sha256": request_sha,
            "score_plan_sha256": request["score_plan_sha256"],
            "cohort_id": request["cohort_id"],
            "reservation": reservation,
            "reservation_sha256": request["reservation_sha256"],
            "build": build,
            "build_sha256": request["build_sha256"],
        }
        receipts = {}
        reserves = {
            slot["order"]: (index, slot)
            for index, slot in enumerate(plan["reserve"], start=primary_count)
        }
        calls = 0
        status = "complete"
        try:
            for index, slot in enumerate(plan["primary"]):
                input_id = slot["id"]
                valid, receipts[input_id], calls = _capture_fake_pair(
                    db,
                    store_fd,
                    bundle_fd,
                    args,
                    request,
                    base,
                    slot,
                    ledgers[input_id],
                    index,
                    calls,
                )
                if valid:
                    continue
                reserve = reserves.pop(slot["order"], None)
                if reserve is not None:
                    ordinal, extra = reserve
                    extra_id = extra["id"]
                    valid, receipts[extra_id], calls = _capture_fake_pair(
                        db,
                        store_fd,
                        bundle_fd,
                        args,
                        request,
                        base,
                        extra,
                        ledgers[extra_id],
                        ordinal,
                        calls,
                        replaces=input_id,
                    )
                if not valid:
                    status = "exhausted"
                    break
        except (KeyboardInterrupt, Refused, OSError):
            with db:
                db.execute(
                    "UPDATE arms SET status = 'interrupted' WHERE status = 'started'"
                    " AND input_id IN (SELECT input_id FROM attempts WHERE plan_sha256 = ?)",
                    (request_sha,),
                )
                db.execute(
                    "UPDATE attempts SET status = 'interrupted'"
                    " WHERE status = 'started' AND plan_sha256 = ?",
                    (request_sha,),
                )
                db.execute(
                    "UPDATE claims SET status = 'interrupted' WHERE plan_sha256 = ?",
                    (request_sha,),
                )
            raise
        with db:
            db.execute(
                "UPDATE claims SET status = ? WHERE plan_sha256 = ?",
                (status, request_sha),
            )
        if status == "exhausted":
            raise Refused("fake pair exhausted its predeclared inputs")
        print(
            canonical_bytes(
                {
                    "format": "paired-score-receipts-v1",
                    "plan_sha256": request["score_plan_sha256"],
                    "pairs": receipts,
                }
            ).decode("ascii")
        )


def _custody(args: argparse.Namespace) -> None:
    with _private_directory(args.store) as store_fd:
        try:
            flock(store_fd, LOCK_EX | LOCK_NB)
        except BlockingIOError as exc:
            raise Refused("custody store is busy") from exc
        initializing = args.operation == "init-mock"
        name = "claims.sqlite3"
        if initializing:
            fd = os.open(
                name, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600, dir_fd=store_fd
            )
            os.close(fd)
        os.close(_private_fd(store_fd, name))
        database = f"file:/proc/self/fd/{store_fd}/{name}?mode=rw"
        with closing(sqlite3.connect(database, uri=True)) as db:
            db.execute("PRAGMA synchronous = EXTRA")
            db.execute("PRAGMA foreign_keys = ON")
            if initializing:
                db.executescript(DATABASE_SCHEMA)
                os.fsync(store_fd)
            elif db.execute("PRAGMA user_version").fetchone() != (1,):
                raise Refused("custody store is not initialized for this mock schema")
            elif args.operation == "dispatch-fake":
                _dispatch_fake(db, store_fd, args)
            else:
                _run(db, args)


class PrivateArgumentParser(argparse.ArgumentParser):
    def error(self, _message):
        # argparse's default diagnostic can echo caller data.
        self.exit(2, "cohort handoff: invalid arguments; use --help\n")


def _arm_number(value: str) -> int:
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("arm number starts at one")
    return number


def main() -> int:
    parser = PrivateArgumentParser(description=__doc__, allow_abbrev=False)
    commands = parser.add_subparsers(dest="operation", required=True)
    for operation in ("init-mock", "run-mock", "resume-mock"):
        command = commands.add_parser(operation, allow_abbrev=False)
        command.add_argument("--store", required=True, type=Path)
        if operation != "init-mock":
            command.add_argument("--bundle", required=True, type=Path)
            command.add_argument("--pins", required=True, type=Path)
            mock = command.add_mutually_exclusive_group()
            mock.add_argument("--mock-invalid-all", action="store_true")
            mock.add_argument("--mock-invalid-at", type=_arm_number)
            mock.add_argument("--mock-pause-at", type=_arm_number)
    fake = commands.add_parser("dispatch-fake", allow_abbrev=False)
    fake.add_argument("--store", required=True, type=Path)
    fake.add_argument("--bundle", required=True, type=Path)
    fake.add_argument("--authorization", required=True, type=Path)
    fake.add_argument("--pause-at", type=_arm_number)
    args = parser.parse_args()
    os.umask(0o077)

    def interrupt(_signum, _frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, interrupt)
    try:
        _custody(args)
    except Refused as exc:
        print(f"cohort handoff: {exc}", file=sys.stderr)
    except KeyboardInterrupt:
        print("cohort handoff: interrupted", file=sys.stderr)
    except (OSError, sqlite3.Error, ValueError, RecursionError):
        print(
            "cohort handoff: invalid file or unavailable custody state", file=sys.stderr
        )
    else:
        return 0
    return 2


if __name__ == "__main__":
    sys.exit(main())
