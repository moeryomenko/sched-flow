"""Synthetic-only SQLite claim model; never authorizes or runs workloads."""

import json
import re
import sqlite3
from contextlib import contextmanager


class Refused(ValueError):
    """The requested synthetic transition is not permitted."""


def _digest(value):
    if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{64}", value):
        raise Refused("invalid digest")
    return value


def _text(value):
    if not isinstance(value, str) or not value:
        raise Refused("invalid attempt identity")
    return value


@contextmanager
def _transaction(db):
    db.execute("BEGIN IMMEDIATE")
    try:
        yield
        db.commit()
    except BaseException:
        db.rollback()
        raise


class _SyntheticConnection(sqlite3.Connection):
    pass


def _verify(db, expected_store_id):
    if not isinstance(db, _SyntheticConnection) or db.store_id != expected_store_id:
        raise Refused("synthetic store identity mismatch")
    try:
        version = db.execute("PRAGMA user_version").fetchone()
        marker = db.execute("SELECT format, store_id FROM synthetic_store").fetchall()
    except sqlite3.Error as exc:
        raise Refused("invalid synthetic store") from exc
    if version != (5,) or marker != [("release-synthetic-store-v1", expected_store_id)]:
        raise Refused("invalid synthetic store marker or identity")


def initialize(db, store_id):
    """Initialize an empty, caller-owned synthetic database connection."""
    if not isinstance(store_id, str) or not re.fullmatch(
        r"[a-z0-9][a-z0-9-]{0,127}", store_id
    ):
        raise Refused("invalid synthetic store ID")
    db.execute("PRAGMA foreign_keys = ON")
    db.execute("PRAGMA synchronous = EXTRA")
    db.executescript(
        """
    CREATE TABLE synthetic_store (format TEXT NOT NULL, store_id TEXT NOT NULL);
    CREATE TABLE claims (request TEXT PRIMARY KEY, phase TEXT NOT NULL);
    CREATE TABLE attempts (
        request TEXT NOT NULL REFERENCES claims, ordinal INTEGER NOT NULL,
        family TEXT NOT NULL, case_name TEXT NOT NULL, load_name TEXT NOT NULL,
        slot TEXT NOT NULL, descriptor TEXT NOT NULL, first_arm TEXT NOT NULL, is_primary INTEGER NOT NULL,
        PRIMARY KEY (request, ordinal), UNIQUE (family, case_name, load_name, slot)
    );
    CREATE TABLE blocks (
        digest TEXT NOT NULL, request TEXT NOT NULL, ordinal INTEGER NOT NULL,
        position INTEGER NOT NULL, PRIMARY KEY (request, ordinal, position), FOREIGN KEY (request, ordinal)
            REFERENCES attempts(request, ordinal)
    );
    CREATE TABLE arms (
        sequence INTEGER PRIMARY KEY AUTOINCREMENT, request TEXT NOT NULL,
        ordinal INTEGER NOT NULL, position INTEGER NOT NULL, arm TEXT NOT NULL,
        input_commitment TEXT NOT NULL, capture_sha256 TEXT,
        UNIQUE (request, ordinal, position),
        FOREIGN KEY (request, ordinal) REFERENCES attempts(request, ordinal)
    );
    PRAGMA user_version = 5;
    """
    )
    with db:
        db.execute(
            "INSERT INTO synthetic_store VALUES (?, ?)",
            ("release-synthetic-store-v1", store_id),
        )


def connect(path, expected_store_id):
    """Open an existing synthetic store; the caller must close the connection."""
    db = sqlite3.connect(
        f"file:{path}?mode=rw", uri=True, timeout=5, factory=_SyntheticConnection
    )
    db.execute("PRAGMA foreign_keys = ON")
    db.execute("PRAGMA synchronous = EXTRA")
    db.store_id = expected_store_id
    try:
        _verify(db, expected_store_id)
    except BaseException:
        db.close()
        raise
    return db


def claim(db, request_sha256, phase, attempts, primary_ordinals, *, expected_store_id):
    """Reserve every supplied attempt and ordered effective block atomically."""
    _digest(request_sha256)
    if phase not in ("calibration", "held-out") or not attempts:
        raise Refused("invalid phase or empty request")
    if (
        not isinstance(primary_ordinals, set)
        or not primary_ordinals
        or any(
            type(n) is not int or n < 0 or n >= len(attempts) for n in primary_ordinals
        )
    ):
        raise Refused("invalid primary ordinals")
    try:
        with _transaction(db):
            _verify(db, expected_store_id)
            db.execute("INSERT INTO claims VALUES (?, ?)", (request_sha256, phase))
            for ordinal, attempt in enumerate(attempts):
                if set(attempt) != {
                    "family",
                    "case",
                    "load",
                    "slot_id",
                    "descriptor_sha256",
                    "effective_block_sha256",
                    "arms",
                    "order",
                }:
                    raise Refused("invalid attempt fields")
                family, case, load, slot = (
                    _text(attempt[k]) for k in ("family", "case", "load", "slot_id")
                )
                descriptor = _digest(attempt["descriptor_sha256"])
                arms = attempt["arms"]
                if (
                    arms not in (["fixed", "candidate"], ["candidate", "fixed"])
                    or attempt["order"] != f"{arms[0]}-first"
                ):
                    raise Refused("invalid arm order")
                blocks = attempt["effective_block_sha256"]
                if not isinstance(blocks, list) or not blocks:
                    raise Refused("missing effective blocks")
                db.execute(
                    "INSERT INTO attempts VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (
                        request_sha256,
                        ordinal,
                        family,
                        case,
                        load,
                        slot,
                        descriptor,
                        arms[0],
                        int(ordinal in primary_ordinals),
                    ),
                )
                for position, block in enumerate(blocks):
                    _digest(block)
                    if db.execute(
                        "SELECT 1 FROM blocks WHERE digest = ? AND (request != ? OR ordinal != ?)",
                        (block, request_sha256, ordinal),
                    ).fetchone():
                        raise Refused("effective block already reserved")
                    db.execute(
                        "INSERT INTO blocks VALUES (?, ?, ?, ?)",
                        (_digest(block), request_sha256, ordinal, position),
                    )
    except sqlite3.IntegrityError as exc:
        raise Refused("request, slot or effective block already reserved") from exc


class _Started:
    def __init__(self, db, sequence):
        self.db = db
        self.sequence = sequence
        self.used = False


class _Continuation:
    def __init__(self, db, request, ordinal, sequence):
        self.db = db
        self.request = request
        self.ordinal = ordinal
        self.sequence = sequence


def start(db, request_sha256, phase, ordinal, arm, effective_blocks, continuation=None):
    """Commit a started arm before synthetic work and return its sequence."""
    _digest(request_sha256)
    if not isinstance(effective_blocks, list) or not effective_blocks:
        raise Refused("invalid effective blocks")
    for block in effective_blocks:
        _digest(block)
    input_commitment = json.dumps(effective_blocks, separators=(",", ":"))
    if type(ordinal) is not int or ordinal < 0:
        raise Refused("invalid ordinal")
    with _transaction(db):
        _verify(db, db.store_id if isinstance(db, _SyntheticConnection) else None)
        row = db.execute(
            "SELECT first_arm, is_primary FROM attempts JOIN claims USING (request) WHERE request = ? AND ordinal = ? AND phase = ?",
            (request_sha256, ordinal, phase),
        ).fetchone()
        if row is None:
            raise Refused("unknown attempt")
        if not row[1]:
            raise Refused("reserve eligibility is unsupported")
        unfinished = db.execute(
            "SELECT request, ordinal FROM arms GROUP BY request, ordinal HAVING COUNT(*) < 2 OR SUM(capture_sha256 IS NULL) > 0"
        ).fetchall()
        if any(item != (request_sha256, ordinal) for item in unfinished):
            raise Refused("another attempt is unfinished")
        frozen = [
            row[0]
            for row in db.execute(
                "SELECT digest FROM blocks WHERE request = ? AND ordinal = ? ORDER BY position",
                (request_sha256, ordinal),
            )
        ]
        if frozen != effective_blocks:
            raise Refused("effective blocks differ from claim")
        prior = db.execute(
            "SELECT position, capture_sha256, input_commitment, sequence FROM arms WHERE request = ? AND ordinal = ? ORDER BY position",
            (request_sha256, ordinal),
        ).fetchall()
        if not prior:
            position, expected = 0, row[0]
        elif (
            len(prior) == 1
            and prior[0][1] is not None
            and prior[0][2] == input_commitment
            and isinstance(continuation, _Continuation)
            and continuation.db is db
            and continuation.request == request_sha256
            and continuation.ordinal == ordinal
            and continuation.sequence == prior[0][3]
        ):
            position, expected = 1, "candidate" if row[0] == "fixed" else "fixed"
        else:
            raise Refused("attempt spent or already complete")
        if arm != expected:
            raise Refused("arm out of order")
        sequence = db.execute(
            "INSERT INTO arms (request, ordinal, position, arm, input_commitment) VALUES (?, ?, ?, ?, ?)",
            (request_sha256, ordinal, position, arm, input_commitment),
        ).lastrowid
    return _Started(db, sequence)


def captured(db, started, capture_sha256):
    """Record a synthetic capture hash after the caller confirms teardown."""
    _digest(capture_sha256)
    if not isinstance(started, _Started) or started.db is not db or started.used:
        raise Refused("invalid live started handle")
    with _transaction(db):
        _verify(db, db.store_id if isinstance(db, _SyntheticConnection) else None)
        changed = db.execute(
            "UPDATE arms SET capture_sha256 = ? WHERE sequence = ? AND capture_sha256 IS NULL",
            (capture_sha256, started.sequence),
        ).rowcount
        if changed != 1:
            raise Refused("unknown or completed arm")
    started.used = True
    row = db.execute(
        "SELECT request, ordinal, position FROM arms WHERE sequence = ?",
        (started.sequence,),
    ).fetchone()
    if row[2] == 0:
        return _Continuation(db, row[0], row[1], started.sequence)
