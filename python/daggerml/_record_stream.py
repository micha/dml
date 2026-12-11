"""Caller-side dependency-first DMLL assembly from bounded native record exports.

Traversal metadata is disk-backed; one source read snapshot owns all reads.
The native importer remains the authority for complete stream validation.
"""

from contextlib import closing
from pathlib import Path
import sqlite3
import struct
from tempfile import TemporaryDirectory

from . import core
from ._sync_files import COUNT_MAX, TOTAL_MAX, HEADER, FRAME, copy_bytes, require


def _dependencies(kind, packed):
    if kind == core.REC_DATUM:
        _, datum_kind = core.datum_decode(packed)
        if datum_kind in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_ERROR):
            yield from ((core.REC_DATUM, member) for member in core.datum_members(packed))
        elif datum_kind == core.DATUM_MAP:
            for key, value in core.datum_members(packed):
                yield core.REC_DATUM, key
                yield core.REC_DATUM, value
        return
    view, target, count = core.object_decode(packed)
    if kind == core.REC_NODE:
        _, node_kind = core.object_view_info(view)
        yield (core.REC_DATUM if node_kind in (core.NODE_LITERAL, core.NODE_ERROR) else core.REC_DAG), target
    elif kind == core.REC_DAG:
        yield core.REC_NODE, target
        for index in range(count):
            yield core.REC_NODE, core.object_view_binding(view, index)[0]
    elif kind == core.REC_TREE:
        for index in range(count):
            yield core.REC_DAG, core.object_view_entry(view, index)[0]
    elif kind == core.REC_COMMIT:
        yield core.REC_TREE, target
        for index in range(count):
            yield core.REC_COMMIT, core.object_view_parent(view, index)


def export_stream(repo, root, path, ref=None, *, ref_kind="head", roots=None, selections=()):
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
        def header(count):
            if batch:
                return struct.pack("<4sIIIQ", b"DMLL", 2, len(selected_roots), 0, count) + b"".join(selected_roots)
            return HEADER.pack(b"DMLL", 1, root, count)
        with TemporaryDirectory(prefix=".dml-records-", dir=path.parent) as tmp:
            frame = Path(tmp) / "frame"
            with closing(sqlite3.connect(Path(tmp) / "index.sqlite")) as index, path.open("xb") as output:
                owned = True
                index.execute("PRAGMA cache_size=-1024")
                index.execute("PRAGMA temp_store=FILE")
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
