"""Host lifetime/conversion adapter for bounded native snapshot export."""

from pathlib import Path

from . import core
from ._sync_files import require


def export_stream(repo, root, path, ref=None, *, ref_kind="head", roots=None, selections=(),
                  reachable_only=False):
    """Create a fresh local stream in one read snapshot; return copied roots."""
    require(ref_kind in ("head", "tag"), "source ref kind", "invalid_argument")
    path = Path(path)
    batch = roots is not None
    selected = []
    if ref is not None:
        selected.append((core.REF_TAG if ref_kind == "tag" else core.REF_HEAD, ref, None))
    for kind, name, expected in selections:
        require(kind in ("head", "tag"), "source ref kind", "invalid_argument")
        selected.append((core.REF_TAG if kind == "tag" else core.REF_HEAD,
                         name.encode("ascii"), expected))
    supplied = tuple(roots) if batch else () if ref is not None else (root,)
    txn = core.txn_begin(repo, core.TXN_READ)
    try:
        result = core.txn_export_file(txn, path, path.parent, supplied, tuple(selected), reachable_only)
    except core.Error as error:
        # Keep the existing host/protocol status surface while the native service
        # retains its separate category, exact core cause and cleanup diagnostics.
        if error.args[0] in ("conflict", "core_error", "resource_error") and error.cause != "ok":
            converted = core.Error(error.cause, *error.args[1:])
            converted.__dict__.update(error.__dict__)
            raise converted from error
        raise
    finally:
        core.txn_abort(txn)
    return list(result["roots"]) if batch else result["roots"][0]
