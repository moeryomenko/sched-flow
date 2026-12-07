"""Private bounded SQLite staging for opt-in native index streaming.

The bound covers database pages, not Python, SQLite caches or OS memory.
The caller independently trusts the scratch directory and cleans up through
this context manager. No authority or capture validation is established here.
"""

import json
import os
import sqlite3
import tempfile
from contextlib import contextmanager


@contextmanager
def open_store(options):
    if (
        type(options) is not dict
        or set(options) != {"directory", "max_bytes"}
        or type(options["directory"]) is not str
        or not options["directory"]
        or type(options["max_bytes"]) is not int
        or not 65536 <= options["max_bytes"] <= 2**40
    ):
        raise ValueError("invalid index scratch bounds")
    pages = options["max_bytes"] // 4096
    try:
        with tempfile.TemporaryDirectory(
            prefix="sched-index-", dir=options["directory"]
        ) as directory:
            path = os.path.join(directory, "index.sqlite")
            db = sqlite3.connect(path, isolation_level=None)
            try:
                db.execute("PRAGMA page_size=4096")
                if db.execute("PRAGMA journal_mode=OFF").fetchone()[0] != "off":
                    raise ValueError("cannot disable index scratch journal")
                db.execute("PRAGMA synchronous=OFF")
                db.execute("PRAGMA temp_store=MEMORY")
                db.execute("PRAGMA mmap_size=0")
                db.execute("PRAGMA cache_size=-256")
                if db.execute(f"PRAGMA max_page_count={pages}").fetchone()[0] != pages:
                    raise ValueError("cannot enforce index scratch limit")
                db.executescript(
                    """
                    CREATE TABLE blocks (owner TEXT NOT NULL, ordinal INTEGER NOT NULL,
                        path TEXT NOT NULL, digest TEXT NOT NULL,
                        PRIMARY KEY(owner, ordinal)) WITHOUT ROWID;
                    CREATE INDEX block_path ON blocks(path);
                    CREATE INDEX block_digest ON blocks(digest);
                    CREATE TABLE chunks (path TEXT PRIMARY KEY, digest TEXT NOT NULL UNIQUE)
                        WITHOUT ROWID;
                """
                )
                yield Store(db)
            finally:
                db.close()
    except sqlite3.Error as error:
        raise ValueError("index scratch storage failed or exceeded bound") from error


class Store:
    def __init__(self, db):
        self.db = db

    @staticmethod
    def _owner(identity):
        return json.dumps(identity, ensure_ascii=True, separators=(",", ":"))

    def add_chunk(self, path, digest):
        if self.db.execute(
            "SELECT 1 FROM blocks WHERE path=? LIMIT 1", (path,)
        ).fetchone():
            raise ValueError("chunk path reused as block path")
        try:
            self.db.execute("INSERT INTO chunks VALUES (?, ?)", (path, digest))
        except sqlite3.IntegrityError as error:
            raise ValueError(
                "chunk count, records or identity exceeds bound"
            ) from error

    def add_block(self, identity, block, distinct):
        owner = self._owner(identity)
        path, digest = block["path"], block["sha256"]
        if self.db.execute("SELECT 1 FROM chunks WHERE path=?", (path,)).fetchone():
            raise ValueError("chunk path reused as block path")
        previous = self.db.execute(
            "SELECT owner,digest FROM blocks WHERE path=? LIMIT 1", (path,)
        ).fetchone()
        if previous is not None and (distinct or previous != (owner, digest)):
            raise ValueError("block path reused")
        previous = self.db.execute(
            "SELECT owner FROM blocks WHERE digest=? LIMIT 1", (digest,)
        ).fetchone()
        if previous is not None and (distinct or previous[0] != owner):
            raise ValueError("block digest reused")
        self.db.execute(
            "INSERT INTO blocks VALUES (?, ?, ?, ?)",
            (owner, block["ordinal"], path, digest),
        )

    def blocks(self, identity):
        for ordinal, path, digest in self.db.execute(
            "SELECT ordinal,path,digest FROM blocks WHERE owner=? ORDER BY ordinal",
            (self._owner(identity),),
        ):
            yield dict(ordinal=ordinal, path=path, sha256=digest)
