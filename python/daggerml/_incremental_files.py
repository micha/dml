"""Native DMLM v1 codec, typed staging and snapshot inventory adapters."""

from pathlib import Path

from daggerml import core
from ._sync_files import SyncError, checked_digest, repository, require

PROFILE = "dml-incremental-sync-v1"


def native_manifest(call, *args, **kwargs):
    """Keep the private sync error boundary; C owns all format decisions."""
    try:
        return call(*args, **kwargs)
    except core.Error as error:
        cause = getattr(error, "cause", "ok")
        status = (cause if cause != "ok" and (error.args[0] in
                  ("conflict", "core_error", "resource_error") or cause == "invalid_payload")
                  else error.args[0])
        raise SyncError(status, getattr(error, "stage", "manifest")) from error


class CanonicalManifest:
    """Copied metadata; each traversal owns and closes its native file handle."""

    def __init__(self, path, digest=None):
        self.path = Path(path)
        if digest is not None:
            checked_digest(digest)
        handle = native_manifest(core.manifest_open, self.path,
                                 None if digest is None else bytes.fromhex(digest))
        try:
            info = native_manifest(core.manifest_info, handle)
        finally:
            core.manifest_close(handle)
        self.digest = info["manifest_sha256"].hex()
        self.size = info["manifest_bytes"]
        self.count = info["record_count"]
        self.total = info["total_bytes"]
        self.stream_hash = info["stream_sha256"].hex()
        self.roots = [root.hex() for root in info["roots"]]

    @property
    def root(self):
        require(len(self.roots) == 1, "single-root manifest")
        return self.roots[0]

    def check_intent(self, intent):
        # Copied-value consistency only. Native operation validation owns which
        # selections/actions (including delete-only batches) are admissible.
        roots = intent["roots"] if "roots" in intent else [intent["root"]]
        require(self.roots == roots and self.stream_hash == intent["stream_sha256"]
                and self.digest == intent["manifest_sha256"], "manifest identity")

    def records(self):
        handle = native_manifest(core.manifest_open, self.path, bytes.fromhex(self.digest))
        try:
            while True:
                row = native_manifest(core.manifest_next, handle)
                if row is None:
                    return
                kind, identifier, digest, size = row
                yield kind, identifier, digest.hex(), size
        finally:
            core.manifest_close(handle)

    def rows(self):
        for _, _, digest, size in self.records():
            yield digest, size

    def assemble(self, files, path):
        handle = native_manifest(core.manifest_open, self.path, bytes.fromhex(self.digest))
        try:
            native_manifest(core.manifest_assemble, handle, files.directory, path, None)
        finally:
            core.manifest_close(handle)


class Manifest(CanonicalManifest):
    """Scalar/pointer boundary: exactly one root of the canonical grammar."""

    def __init__(self, path, digest=None):
        super().__init__(path, digest)
        require(len(self.roots) == 1, "single-root manifest")


def split_stream(path, files, manifest_path, ref_kind="head", *, scalar=True):
    require(ref_kind in ("head", "tag"), "manifest ref kind", "invalid_argument")
    files.directory.mkdir(parents=True, exist_ok=True)
    info = native_manifest(core.manifest_split, path, files.directory, manifest_path, None)
    if scalar and len(info["roots"]) != 1:
        Path(manifest_path).unlink()
        require(False, "single-root manifest")
    return (Manifest if scalar else CanonicalManifest)(manifest_path, info["manifest_sha256"].hex())


def capture_native(repo, files, roots, selections=(), *, reachable_only=False, per_root=False):
    """One read snapshot; native capture never imports a disposable repository."""
    files.directory.mkdir(parents=True, exist_ok=True)
    tx = core.txn_begin(repo, core.TXN_READ)
    try:
        return core.manifest_capture(tx, files.directory, None, tuple(roots), tuple(selections),
                                     reachable_only, per_root)
    except core.Error as error:
        if error.args[0] in ("conflict", "core_error", "resource_error") and error.cause != "ok":
            converted = core.Error(error.cause, *error.args[1:])
            converted.__dict__.update(error.__dict__)
            raise converted from error
        raise
    finally:
        core.txn_abort(tx)


def capture(path, root, files, map_size, ref=None, ref_kind="head", *, repo_handle=None,
            reachable_only=False):
    require(ref_kind in ("head", "tag"), "capture ref kind", "invalid_argument")
    selected = () if ref is None else ((core.REF_HEAD if ref_kind == "head" else core.REF_TAG,
                                       ref.encode("ascii"), root),)
    with repository(path, map_size, repo_handle=repo_handle) as repo:
        try:
            result = capture_native(repo, files, (root,), selected, reachable_only=reachable_only)
        except core.Error as error:
            # Scalar selection historically terminates the read-only SSH
            # exchange on a moved source. C owns the guards-first decision;
            # retain that host error family so a caller translating the error
            # cannot leave the server waiting for another request.
            if (getattr(error, "stage", None) == "export.selection"
                    and getattr(error, "cause", None) == "invalid_state"):
                raise SyncError("invalid_state", "source") from error
            raise
    info = result["union"]
    require(info["roots"] == (root,), "source", "invalid_state")
    digest = info["manifest_sha256"].hex()
    return Manifest(files.path("manifests", digest), digest)


def materialize(path, files, manifest, map_size, *, repo_handle=None):
    """Native typed inventory ends its read snapshot before host/network IO."""
    files.directory.mkdir(parents=True, exist_ok=True)
    handle = native_manifest(core.manifest_open, manifest.path, bytes.fromhex(manifest.digest))
    try:
        with repository(path, map_size, repo_handle=repo_handle) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                native_manifest(core.manifest_inventory, txn, handle, files.directory, None)
            finally:
                core.txn_abort(txn)
    finally:
        core.manifest_close(handle)
