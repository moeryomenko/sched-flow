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
from collections.abc import Iterator, Mapping
from contextlib import closing, contextmanager
from dataclasses import dataclass, replace
from fcntl import LOCK_EX, LOCK_NB, flock
from pathlib import Path
from types import MappingProxyType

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


def _run(db: sqlite3.Connection, args: argparse.Namespace) -> None:
    store = db.execute("SELECT store_id FROM custody_store").fetchall()
    if len(store) != 1:
        raise Refused("invalid mock custody store identity")
    store_id = _token(store[0][0], "[a-f0-9]{32}")
    data, binding, pairs = _validate(args.bundle, args.pins, store_id)
    plan_sha = _sha256(data)
    if args.operation == "run-mock":
        try:
            with db:
                db.execute(
                    "INSERT INTO claims VALUES (?, ?, ?, ?, 'active')",
                    (
                        plan_sha,
                        binding["cohort_id"],
                        binding["cohort_sha256"],
                        data.decode(),
                    ),
                )
                db.executemany(
                    "INSERT INTO attempts VALUES (?, ?, ?, ?, ?, ?, 'unstarted')",
                    (
                        (
                            pin.input_id,
                            pin.input_sha256,
                            plan_sha,
                            pair.group_index,
                            pair.pair_index,
                            attempt_index,
                        )
                        for pair in pairs
                        for attempt_index, pin in enumerate(pair.inputs)
                    ),
                )
        except sqlite3.IntegrityError as exc:
            raise Refused(
                "cohort or input is already claimed, or the plan repeats input"
            ) from exc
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
