"""Caller-side dependency-first DMLL assembly from bounded native record exports.

Traversal metadata is disk-backed; one source read snapshot owns all reads.
The native importer remains the authority for complete stream validation.
"""

from contextlib import closing
from pathlib import Path
import sqlite3
from tempfile import TemporaryDirectory

from . import core
from ._sync_files import COUNT_MAX, TOTAL_MAX, HEADER, FRAME, copy_bytes, require


def _dependencies(kind, packed):
    # The exported frame supplies kind; dependency semantics belong to the
    # checked native packed-record API, including every ordered commit parent.
    return core.record_dependencies(packed)


def _require_live_roots(txn, roots, index):
    """Authorize only live head/tag ancestry, using the export's read snapshot.

    Tracking, index refs and historical native receipts deliberately confer no
    untrusted-wire read privilege. Traversal state stays disk-backed.
    """
    wanted = set(roots)
    if not wanted:
        return
    index.execute("CREATE TABLE live (id BLOB PRIMARY KEY, done INTEGER) WITHOUT ROWID")
    index.execute("CREATE INDEX live_pending ON live(done,id)")
    for getter in (core.txn_ref_list, core.txn_tag_list):
        for _, identifier in getter(txn):
            index.execute("INSERT OR IGNORE INTO live VALUES (?,0)", (identifier,))
    count = 0
    while row := index.execute("SELECT id FROM live WHERE done=0 LIMIT 1").fetchone():
        identifier = row[0]
        count += 1
        require(count <= COUNT_MAX, "live ancestry count", "invalid_bounds")
        # Reading even an exact live tip validates that it is a commit before
        # granting authority. Full selected closure validation follows below.
        try:
            view, _, parents = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, identifier))
        except core.Error as error:
            if error.args[0] == "not_found":
                raise core.Error("integrity_error", 0, "live source commit is missing") from error
            raise
        wanted.discard(identifier)
        if not wanted:
            index.execute("DROP TABLE live")
            return
        index.execute("UPDATE live SET done=1 WHERE id=?", (identifier,))
        for position in range(parents):
            index.execute("INSERT OR IGNORE INTO live VALUES (?,0)",
                          (core.object_view_parent(view, position),))
        index.commit()
    require(False, "saved roots are no longer live-reachable", "not_found")


def export_stream(repo, root, path, ref=None, *, ref_kind="head", roots=None, selections=(),
                  reachable_only=False):
    """Create a fresh trusted local stream; return the root selected in one snapshot."""
    require(ref_kind in ("head", "tag"), "source ref kind", "invalid_argument")
    path = Path(path)
    txn = core.txn_begin(repo, core.TXN_READ)
    owned = False
    selected_ref = False
    try:
        if ref is not None:
            getter = core.txn_tag_get if ref_kind == "tag" else core.txn_ref_get
            root = getter(txn, ref)
            selected_ref = True
        for kind, name, expected in selections:
            getter = core.txn_tag_get if kind == "tag" else core.txn_ref_get
            require(getter(txn, name.encode("ascii")) == expected, "batch source changed", "invalid_state")
        if selections:
            selected_ref = True
        batch = roots is not None
        selected_roots = sorted(set(roots)) if batch else [root]
        require(len(selected_roots) <= 256 and all(type(value) is bytes and len(value) == 16
                for value in selected_roots), "source roots", "invalid_argument")
        def header(count):
            return (HEADER.pack(b"DMLL", 1, len(selected_roots), 0, count)
                    + b"".join(selected_roots))
        with TemporaryDirectory(prefix=".dml-records-", dir=path.parent) as tmp:
            frame = Path(tmp) / "frame"
            with closing(sqlite3.connect(Path(tmp) / "index.sqlite")) as index, path.open("xb") as output:
                owned = True
                index.execute("PRAGMA cache_size=-1024")
                index.execute("PRAGMA temp_store=FILE")
                if reachable_only:
                    _require_live_roots(txn, selected_roots, index)
                    selected_ref = True
                index.execute("CREATE TABLE seen (kind INTEGER, id BLOB, state INTEGER, PRIMARY KEY(kind,id)) WITHOUT ROWID")
                index.execute("CREATE TABLE pending (seq INTEGER PRIMARY KEY, kind INTEGER, id BLOB, finish INTEGER)")
                for position, selected in enumerate(reversed(selected_roots)):
                    index.execute("INSERT INTO pending VALUES (?,?,?,0)", (position, core.REC_COMMIT, selected))
                output.write(header(0))
                count, total, sequence = 0, len(header(0)), len(selected_roots)
                while row := index.execute("SELECT seq,kind,id,finish FROM pending ORDER BY seq DESC LIMIT 1").fetchone():
                    seq, kind, identifier, finish = row
                    index.execute("DELETE FROM pending WHERE seq=?", (seq,))
                    if finish:
                        core.txn_export_record_file(txn, kind, identifier, frame)
                        try:
                            size = frame.stat().st_size
                            total += size
                            require(total <= TOTAL_MAX, "stream total", "invalid_bounds")
                            with frame.open("rb") as source:
                                copy_bytes(source, output, size)
                        finally:
                            frame.unlink(missing_ok=True)
                        index.execute("UPDATE seen SET state=2 WHERE kind=? AND id=?", (kind, identifier))
                        index.commit()
                        continue
                    state = index.execute("SELECT state FROM seen WHERE kind=? AND id=?", (kind, identifier)).fetchone()
                    if state:
                        require(state[0] == 2, "cycle in selected closure")
                        index.commit()
                        continue
                    count += 1
                    require(count <= COUNT_MAX, "stream count", "invalid_bounds")
                    core.txn_export_record_file(txn, kind, identifier, frame)
                    try:
                        with frame.open("rb") as source:
                            source.read(FRAME.size)
                            packed = source.read()
                        dependencies = list(_dependencies(kind, packed))
                    finally:
                        frame.unlink(missing_ok=True)
                    index.execute("INSERT INTO seen VALUES (?,?,1)", (kind, identifier))
                    sequence += 1
                    index.execute("INSERT INTO pending VALUES (?,?,?,1)", (sequence, kind, identifier))
                    for child_kind, child_id in reversed(dependencies):
                        sequence += 1
                        index.execute("INSERT INTO pending VALUES (?,?,?,0)", (sequence, child_kind, child_id))
                    # Bound SQLite dirty state independently of the closure size.
                    index.commit()
                output.seek(0)
                output.write(header(count))
        return selected_roots if batch else root
    except BaseException as error:
        if owned:
            path.unlink(missing_ok=True)
        if selected_ref and isinstance(error, core.Error) and error.args[0] == "not_found":
            raise core.Error("integrity_error", 0, "selected source closure is missing an object") from error
        raise
    finally:
        core.txn_abort(txn)
