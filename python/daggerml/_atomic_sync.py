"""Bounded atomic typed batches; native transactions and CAS own publication."""

from pathlib import Path
import time
from tempfile import TemporaryDirectory

from . import core
from ._sync_files import (Files, SyncError, checked_name, checked_id,
                         encoded, repository, require)
from ._incremental_files import (CanonicalManifest, capture_native,
                                 split_stream as split_canonical_stream)

from . import _operation as operation

PROFILE = operation.PROFILE
JSON_MAX = 256 << 10


def validate_updates(updates, *, tracking=False):
    require(type(updates) is list and (0 if tracking else 1) <= len(updates) <= 256, "batch count", "invalid_argument")
    if not tracking:
        from ._push_receipts import descriptor_inspection
        descriptor_inspection(updates)
        return updates
    seen = set()
    for row in updates:
        require(type(row) is dict and row.keys() == {"kind", "name", "op", "expected", "target"},
                "batch descriptor", "invalid_argument")
        require(row["kind"] in ("head", "tag") and row["op"] in ("put", "force_put", "delete"),
                "batch operation", "invalid_argument")
        checked_name(row["name"])
        checked_id(row["expected"], absent=True)
        checked_id(row["target"], absent=True)
        key = row["kind"], row["name"]
        require(key not in seen, "duplicate batch destination", "invalid_argument")
        seen.add(key)
        require(row["op"] == "put" and row["target"] is not None, "tracking batch put", "invalid_argument")
    return updates


def descriptor_hash(updates):
    from ._push_receipts import descriptor_inspection
    return descriptor_inspection(updates)["updates_sha256"]


def roots_for(updates):
    return sorted({row["target"] for row in updates if row["target"] is not None})


def result_for(updates):
    return {namespace: {row["name"]: row["target"] for row in updates
                        if row["kind"] == kind and row["op"] != "delete"}
            for namespace, kind in (("heads", "head"), ("tags", "tag"))}


def validate_intent(intent):
    return operation.intent(intent)


class BatchManifest(CanonicalManifest):
    def check_intent(self, intent):
        require("roots" in intent, "batch manifest roots")
        super().check_intent(intent)


def manifest(path, digest=None):
    return CanonicalManifest(path, digest)


def split_stream(path, files, output_path):
    result = split_canonical_stream(path, files, output_path, scalar=False)
    return BatchManifest(files.path("manifests", result.digest), result.digest)


def capture_batch(path, updates, files, map_size, *, repo_handle=None, selections=False, pointers=True,
                  reachable_only=False):
    roots = roots_for(updates)
    selected = tuple((core.REF_HEAD if row["kind"] == "head" else core.REF_TAG,
                      row["name"].encode("ascii"), checked_id(row["target"]))
                     for row in updates) if selections else ()
    with repository(path, map_size, repo_handle=repo_handle) as repo:
        result = capture_native(repo, files, [bytes.fromhex(root) for root in roots], selected,
                                reachable_only=reachable_only, per_root=pointers)
    union = result["union"]
    by_root = {one["roots"][0].hex(): one for one in result["per_root"]}
    values = []
    if pointers:
        for kind, root in sorted({(row["kind"], row["target"]) for row in updates if row["target"] is not None}):
            one = by_root[root]
            values.append({"ref_kind": kind, "root": root,
                           "manifest_sha256": one["manifest_sha256"].hex(),
                           "stream_sha256": one["stream_sha256"].hex()})
    return {"roots": roots, "manifest_sha256": union["manifest_sha256"].hex(),
            "stream_sha256": union["stream_sha256"].hex(), "pointers": values}


def check_endpoint(remote):
    from ._incremental_sync import check_capabilities
    caps = check_capabilities(remote.capabilities(), "tag")
    require("atomic_batch" in getattr(remote, "features", ()), "atomic batch capability", "unsupported_profile")
    require(all(hasattr(core, name) for name in ("repo_apply_batch_file_receipt", "repo_lookup_batch_push_receipt",
                "repo_import_file_tracking_batch_remote_expected")), "native atomic batch capability", "unsupported_profile")
    return caps


def local_select(endpoint, updates):
    validate_updates(updates, tracking=True)
    return capture_batch(endpoint.path, updates, endpoint.files, endpoint.map_size,
                         repo_handle=endpoint.repo_handle, selections=True)


def local_lookup(endpoint, intent):
    intent = validate_intent(intent)
    require(intent["action"] == "push", "batch lookup action", "invalid_argument")
    with repository(endpoint.path, endpoint.map_size, repo_handle=endpoint.repo_handle) as repo:
        core.repo_lookup_batch_push_receipt(repo, intent["operation_id"].encode("ascii"), intent["updates"], bytes.fromhex(intent["stream_sha256"]))
    return result_for(intent["updates"])


def local_publish(endpoint, intent):
    intent = validate_intent(intent)
    require(intent["action"] == "push", "batch publication action", "invalid_argument")
    if not endpoint.receipt_ttl_seconds:
        try:
            return local_lookup(endpoint, intent)
        except core.Error as error:
            if error.args[0] != "not_found":
                raise
    union = BatchManifest(endpoint.files.path("manifests", intent["manifest_sha256"]), intent["manifest_sha256"])
    union.check_intent(intent)
    with TemporaryDirectory(prefix="dml-batch-publish-") as tmp:
        stream = Path(tmp) / "input.dmll"
        union.assemble(endpoint.files, stream)
        with repository(endpoint.path, endpoint.map_size, repo_handle=endpoint.repo_handle) as repo:
            callback = getattr(endpoint, "_driver_attempt", None)
            if callback is not None:
                callback()
            core.repo_apply_batch_file_receipt(repo, stream, Path(tmp) / "scratch", intent["updates"],
                intent["operation_id"].encode("ascii"), int(time.time()), endpoint.receipt_ttl_seconds)
    return result_for(intent["updates"])


def resume(state, args, *, lookup=False, local_handle=None, expected_remote=None, saved=None):
    if saved is None:
        from ._operation import State
        with State(state) as opened:
            return resume(state, args, lookup=lookup, local_handle=local_handle,
                          expected_remote=expected_remote, saved=opened)
    from ._sync_driver import resume as drive
    return drive(state, args, lookup=lookup, local_handle=local_handle,
                 expected_remote=expected_remote, batch_result=True, saved=saved)


def cas_select(endpoint, updates):
    from ._sync_driver import select
    return select(endpoint, updates, endpoint.target)


def cas_guard(state, intent):
    for row in intent["updates"]:
        namespace = "tags" if row["kind"] == "tag" else "heads"
        old = state[namespace].get(row["name"])
        require((old["root"] if old else None) == row["expected"], "batch ref guard", "invalid_state")


def cas_receipt(state, intent):
    actual = state["receipts"].get(intent["operation_id"])
    if actual is None:
        return None
    from ._push_receipts import descriptor_inspection, receipt_intent
    # Compare complete canonical descriptors as well as their validated digest.
    # Descriptor order and creation time are not identity.
    other = receipt_intent(actual)
    require(other == {**intent, "local": None}, "batch operation ID collision", "invalid_state")
    return result_for(intent["updates"])


def cas_lookup(endpoint, intent):
    intent = validate_intent(intent)
    require(intent["action"] == "push" and intent["target"] == endpoint.target, "batch lookup target", "invalid_argument")
    _, state = endpoint._snapshot()
    result = cas_receipt(state, intent)
    require(result is not None, "batch receipt as of metadata read", "not_found")
    return result


def cas_publish(endpoint, intent):
    intent = validate_intent(intent)
    require(intent["action"] == "push" and intent["target"] == endpoint.target, "batch publish target", "invalid_argument")
    if endpoint._publication is None or endpoint._publication[0] != encoded(intent):
        etag, state = endpoint._snapshot()
        expired = endpoint._expire(state, int(time.time()))
        existing = cas_receipt(state, intent)
        if existing is not None:
            if expired:
                require(endpoint._cas_metadata(etag, encoded(state)), "batch expiry conflict", "conflict")
            return existing
        endpoint.preflight(intent)
    _, etag, state, expired = endpoint._publication
    endpoint._publication = None
    expired += endpoint._expire(state, int(time.time()))
    existing = cas_receipt(state, intent)
    if existing is not None:
        if expired:
            require(endpoint._cas_metadata(etag, encoded(state)), "batch expiry conflict", "conflict")
        return existing
    cas_guard(state, intent)
    from . import _incremental_sync as sync
    with TemporaryDirectory(prefix="dml-cas-batch-") as tmp:
        tmp = Path(tmp)
        files = endpoint.cache if endpoint.cache is not None else Files(tmp / "data")
        with repository(tmp / "repo", endpoint.map_size, create=True) as repo:
            # Old published closures are validated BEFORE candidate insertion.
            old_pointers = []
            for index, row in enumerate(intent["updates"]):
                namespace = "tags" if row["kind"] == "tag" else "heads"
                old = state[namespace].get(row["name"])
                if old is None:
                    continue
                old_pointers.append(old)
                path = endpoint._load(old, files, tmp, f"old{index}", published=True)
                try:
                    root = core.repo_import_file(repo, path, tmp / f"old-index{index}")
                    tx = core.txn_begin(repo, core.TXN_WRITE)
                    try:
                        create = core.txn_tag_create if row["kind"] == "tag" else core.txn_ref_create
                        create(tx, row["name"].encode("ascii"), root)
                        core.txn_commit(tx)
                    finally:
                        core.txn_abort(tx)
                except core.Error as error:
                    if error.args[0] in ("map_full", "out_of_memory", "storage_error"):
                        raise
                    raise SyncError("integrity_error", "old batch closure") from error
            union = sync._manifest_from_remote(endpoint, intent["manifest_sha256"], files)
            union.check_intent(intent)
            sync._copy_fetch(endpoint, files, union)
            stream = tmp / "new.dmll"
            union.assemble(files, stream)
            core.repo_apply_batch_file_receipt(repo, stream, tmp / "new-index", intent["updates"],
                intent["operation_id"].encode("ascii"), int(time.time()), 0)
            # Independently validate each per-root publication pointer.
            for index, pointer in enumerate(intent["pointers"]):
                path = endpoint._load(pointer, files, tmp, f"candidate{index}")
                root = core.repo_import_file(repo, path, tmp / f"candidate-index{index}")
                require(root.hex() == pointer["root"], "candidate pointer root")
            checked = set()
            for pointer in [*intent["pointers"], {"manifest_sha256": union.digest}, *old_pointers]:
                digest = pointer["manifest_sha256"]
                if digest in checked:
                    continue
                checked.add(digest)
                current = manifest(files.path("manifests", digest), digest)
                require(endpoint.has("manifests", current.digest, current.size), "batch remote manifest")
                for group in sync.batches(current.rows(), endpoint.batch_max):
                    require(all(endpoint.has_batch("pieces", group)), "batch remote piece")
    pointers = {(pointer["ref_kind"], pointer["root"]): pointer for pointer in intent["pointers"]}
    for row in intent["updates"]:
        namespace = "tags" if row["kind"] == "tag" else "heads"
        if row["op"] == "delete":
            del state[namespace][row["name"]]
        else:
            state[namespace][row["name"]] = pointers[row["kind"], row["target"]]
    now = int(time.time())
    endpoint._expire(state, now, exclude=intent["operation_id"])
    state["receipts"][intent["operation_id"]] = operation.receipt(intent, now)
    data = encoded(state)
    from ._object_store import METADATA_MAX
    require(len(data) <= METADATA_MAX, "batch metadata capacity", "invalid_bounds")
    if endpoint._cas_metadata(etag, data):
        return result_for(intent["updates"])
    latest_etag, latest = endpoint._snapshot()
    require(etag is None or latest_etag is not None, "batch metadata disappeared")
    existing = cas_receipt(latest, intent)
    if existing is not None:
        return existing
    cas_guard(latest, intent)
    raise SyncError("conflict", "batch metadata publication")
