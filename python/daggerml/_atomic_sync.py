"""Bounded atomic typed batches; native transactions and CAS own publication."""

import os
from pathlib import Path
import time
from tempfile import TemporaryDirectory

from . import core
from ._sync_files import (Files, SyncError, checked_name, checked_id, checked_digest,
                         encoded, repository, require)
from ._incremental_files import (Manifest, CanonicalManifest, capture, materialize,
                                 split_stream as split_canonical_stream)

PROFILE = "dml-atomic-sync-v1"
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
    from ._incremental_sync import validate_target
    require(type(intent) is dict and intent.get("profile") == PROFILE, "batch intent", "invalid_argument")
    action = intent.get("action")
    base = {"profile", "action", "target", "updates", "roots", "pointers"}
    if action == "push":
        fields = base | {"operation_id", "stream_sha256", "manifest_sha256"}
    else:
        fields = base | {"local_repository", "remote_label"}
        if "manifest_sha256" in intent:
            fields |= {"manifest_sha256", "stream_sha256"}
    require(action in ("push", "fetch") and intent.keys() == fields, "batch intent fields", "invalid_argument")
    validate_target(intent["target"])
    validate_updates(intent["updates"], tracking=action == "fetch")
    require(intent["roots"] == roots_for(intent["updates"]), "batch roots", "invalid_argument")
    if "stream_sha256" in intent:
        checked_digest(intent["stream_sha256"])
        checked_digest(intent["manifest_sha256"])
    require(type(intent["pointers"]) is list, "batch pointers", "invalid_argument")
    wanted = {(row["kind"], row["target"]) for row in intent["updates"] if row["target"] is not None}
    actual = set()
    for pointer in intent["pointers"]:
        require(type(pointer) is dict and pointer.keys() == {"ref_kind", "root", "manifest_sha256", "stream_sha256"},
                "batch root pointer", "invalid_argument")
        require(pointer["ref_kind"] in ("head", "tag"), "batch pointer kind", "invalid_argument")
        checked_id(pointer["root"])
        key = pointer["ref_kind"], pointer["root"]
        require(key in wanted and key not in actual, "batch pointer identity", "invalid_argument")
        actual.add(key)
        checked_digest(pointer["manifest_sha256"])
        checked_digest(pointer["stream_sha256"])
    require(actual == wanted, "batch pointer coverage", "invalid_argument")
    if action == "push":
        checked_name(intent["operation_id"])
    else:
        checked_name(intent["remote_label"])
        require(type(intent["local_repository"]) is str and os.path.isabs(intent["local_repository"]),
                "batch receiving repository", "invalid_argument")
    require(len(encoded(intent)) <= JSON_MAX, "batch intent size", "invalid_bounds")
    return intent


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
    from ._record_stream import export_stream
    roots = roots_for(updates)
    files.directory.mkdir(parents=True, exist_ok=True)
    # Work is outside the administered sidecar: no new cleanup grammar is needed.
    with TemporaryDirectory(prefix="dml-batch-capture-") as tmp:
        tmp = Path(tmp)
        stream = tmp / "capture.dmll"
        selected = [(row["kind"], row["name"], checked_id(row["target"])) for row in updates] if selections else ()
        with repository(path, map_size, repo_handle=repo_handle) as repo:
            export_stream(repo, None, stream, roots=[bytes.fromhex(root) for root in roots], selections=selected,
                          reachable_only=reachable_only)
        union = split_stream(stream, files, tmp / "manifest")
        values = []
        if roots and pointers:
            # Validate the union once, then derive ordinary per-root manifests.
            # CAS live pointers stay independently selectable by single-ref clients.
            with repository(tmp / "repo", map_size, create=True) as repo:
                synthetic = [{"kind": "head", "name": f"root{i}", "op": "put", "expected": None, "target": root}
                             for i, root in enumerate(roots)]
                core.repo_apply_batch_file_receipt(repo, stream, tmp / "scratch", synthetic, b"capture", 0, 0)
                pairs = sorted({(row["kind"], row["target"]) for row in updates if row["target"] is not None})
                for kind, root in pairs:
                    one = capture(tmp / "repo", checked_id(root), files, map_size, ref_kind=kind, repo_handle=repo)
                    values.append({"ref_kind": kind, "root": root, "manifest_sha256": one.digest, "stream_sha256": one.stream_hash})
        return {"roots": roots, "manifest_sha256": union.digest, "stream_sha256": union.stream_hash, "pointers": values}


def check_endpoint(remote):
    from ._incremental_sync import check_capabilities
    caps = check_capabilities(remote.capabilities(), "tag")
    require("atomic_batch" in getattr(remote, "features", ()), "atomic batch capability", "unsupported_profile")
    require(all(hasattr(core, name) for name in ("repo_apply_batch_file_receipt", "repo_lookup_batch_push_receipt",
                "repo_import_file_tracking_batch_remote_expected")), "native atomic batch capability", "unsupported_profile")
    return caps


def local_select(endpoint, updates):
    validate_updates(updates, tracking=True)
    if not updates:
        return {"roots": [], "pointers": []}
    return capture_batch(endpoint.path, updates, endpoint.files, endpoint.map_size,
                         repo_handle=endpoint.repo_handle, selections=True)


def local_lookup(endpoint, intent):
    validate_intent(intent)
    require(intent["action"] == "push", "batch lookup action", "invalid_argument")
    with repository(endpoint.path, endpoint.map_size, repo_handle=endpoint.repo_handle) as repo:
        core.repo_lookup_batch_push_receipt(repo, intent["operation_id"].encode("ascii"), intent["updates"], bytes.fromhex(intent["stream_sha256"]))
    return result_for(intent["updates"])


def local_publish(endpoint, intent):
    validate_intent(intent)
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
            core.repo_apply_batch_file_receipt(repo, stream, Path(tmp) / "scratch", intent["updates"],
                intent["operation_id"].encode("ascii"), int(time.time()), endpoint.receipt_ttl_seconds)
    return result_for(intent["updates"])


def _copy_pointers(remote, files, pointers, args, local_path=None, local_handle=None):
    from . import _incremental_sync as sync
    budget = args.piece_budget
    for pointer in pointers:
        one = sync._manifest_from_remote(remote, pointer["manifest_sha256"], files)
        one.check_intent(pointer)
        if local_path is not None:
            materialize(local_path, files, one, args.map_size, repo_handle=local_handle)
        # One budget spans all roots; deduplicated files do not consume it twice.
        missing = sum(not files.has("pieces", digest, size) for digest, size in one.rows())
        sync._copy_fetch(remote, files, one, budget)
        if budget is not None:
            budget -= missing
        require(remote.has("manifests", one.digest, one.size), "missing selected manifest")
        for group in sync.batches(one.rows(), getattr(remote, "batch_max", 256)):
            require(all(sync.has_batch(remote, "pieces", group)), "missing selected piece")


def _union_from_pointers(files, pointers, updates, map_size, directory):
    with TemporaryDirectory(prefix="dml-batch-union-", dir=directory) as tmp:
        tmp = Path(tmp)
        with repository(tmp / "repo", map_size, create=True) as repo:
            for index, pointer in enumerate(pointers):
                one = Manifest(files.path("manifests", pointer["manifest_sha256"]), pointer["manifest_sha256"])
                one.check_intent(pointer)
                stream = tmp / f"root{index}.dmll"
                one.assemble(files, stream)
                root = core.repo_import_file(repo, stream, tmp / f"index{index}")
                require(root.hex() == pointer["root"], "selected root")
            selection = capture_batch(tmp / "repo", updates, files, map_size, repo_handle=repo, pointers=False)
    return BatchManifest(files.path("manifests", selection["manifest_sha256"]), selection["manifest_sha256"])


def resume(state, args, *, lookup=False, local_handle=None, expected_remote=None):
    from . import _incremental_sync as sync
    intent = sync.load_state(state)
    validate_intent(intent)
    require(not lookup or intent["action"] == "push", "batch lookup requires push", "invalid_argument")
    files = Files(Path(state) / "data")
    if intent["action"] == "fetch" and not intent["updates"]:
        # Empty inventory fetch is a definition-only no-op, not a zero-root
        # transfer union (which is reserved for delete-only publication).
        require("manifest_sha256" not in intent, "empty fetch has no manifest")
        with sync.endpoint(intent["target"], args, files) as remote:
            caps = check_endpoint(remote)
            sync.bind_state(state, intent, caps, sync.receiver_identity(intent["local_repository"]))
        if expected_remote is None:
            from .remotes import canonical_target
            backend = intent["target"]["backend"].encode("ascii")
            expected_remote = backend, canonical_target(backend, {key: value for key, value in intent["target"].items()
                                                                 if key != "backend"})
        with repository(intent["local_repository"], args.map_size, repo_handle=local_handle) as repo:
            tx = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_remote_apply_expected(tx, intent["remote_label"].encode("ascii"), expected_remote,
                                               core.REMOTE_KEEP, None, [])
                core.txn_commit(tx)
            except BaseException:
                core.txn_abort(tx)
                raise
        return result_for([])
    with sync.endpoint(intent["target"], args, files) as remote:
        caps = check_endpoint(remote)
        identity = None
        if intent["action"] == "fetch":
            identity = sync.receiver_identity(intent["local_repository"])
        sync.bind_state(state, intent, caps, identity)
        if intent["action"] == "push":
            if lookup:
                return remote.lookup_batch(intent)
            try:
                return remote.lookup_batch(intent)
            except (core.Error, SyncError) as error:
                if (error.args[0] if isinstance(error, core.Error) else error.status) != "not_found":
                    raise
            union = BatchManifest(files.path("manifests", intent["manifest_sha256"]), intent["manifest_sha256"])
            union.check_intent(intent)
            remote.preflight_batch(intent)
            # CAS needs each ordinary root manifest as well as the union.
            for pointer in intent["pointers"]:
                digest = pointer["manifest_sha256"]
                path = files.path("manifests", digest)
                if not remote.has("manifests", digest, path.stat().st_size):
                    with path.open("rb") as incoming:
                        remote.put("manifests", digest, path.stat().st_size, incoming)
            sync._copy_push(remote, files, union, args.piece_budget)
            from ._state_admin import lifecycle
            lifecycle(state, intent, "outcome_unknown")
            return remote.publish_batch(intent)
        recover = getattr(remote, "recover_fetch", None)
        if recover is not None:
            recover(intent)
        if "manifest_sha256" in intent:
            union = sync._manifest_from_remote(remote, intent["manifest_sha256"], files)
            union.check_intent(intent)
            materialize(intent["local_repository"], files, union, args.map_size, repo_handle=local_handle)
            sync._copy_fetch(remote, files, union, args.piece_budget)
            require(remote.has("manifests", union.digest, union.size), "missing selected batch manifest")
            for group in sync.batches(union.rows(), getattr(remote, "batch_max", 256)):
                require(all(sync.has_batch(remote, "pieces", group)), "missing selected batch piece")
        else:
            _copy_pointers(remote, files, intent["pointers"], args, intent["local_repository"], local_handle)
            union = _union_from_pointers(files, intent["pointers"], intent["updates"], args.map_size, state)
    # Clean source close precedes every receiving write.
    with TemporaryDirectory(prefix="dml-batch-import-", dir=state) as tmp:
        stream = Path(tmp) / "input.dmll"
        union.assemble(files, stream)
        if expected_remote is None:
            from .remotes import canonical_target
            backend = intent["target"]["backend"].encode("ascii")
            target = canonical_target(backend, {key: value for key, value in intent["target"].items() if key != "backend"})
            expected_remote = backend, target
        with repository(intent["local_repository"], args.map_size, repo_handle=local_handle) as repo:
            from ._state_admin import lifecycle
            lifecycle(state, intent, "outcome_unknown")
            core.repo_import_file_tracking_batch_remote_expected(repo, stream, Path(tmp) / "scratch",
                intent["remote_label"].encode("ascii"), intent["updates"], *expected_remote)
    return result_for(intent["updates"])


def cas_select(endpoint, updates):
    validate_updates(updates, tracking=True)
    _, state = endpoint._snapshot()
    pointers = {}
    for row in updates:
        namespace = "tags" if row["kind"] == "tag" else "heads"
        pointer = state[namespace].get(row["name"])
        require(pointer is not None, "batch source missing", "not_found")
        require(pointer["root"] == row["target"], "batch source changed", "invalid_state")
        pointers[row["kind"], row["target"]] = pointer
    return {"roots": roots_for(updates), "pointers": [pointers[key] for key in sorted(pointers)]}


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
    require(other.get("profile") == PROFILE and other["target"] == intent["target"]
            and descriptor_inspection(other["updates"]) == descriptor_inspection(intent["updates"])
            and other["stream_sha256"] == intent["stream_sha256"], "batch operation ID collision", "invalid_state")
    return result_for(intent["updates"])


def cas_lookup(endpoint, intent):
    validate_intent(intent)
    require(intent["action"] == "push" and intent["target"] == endpoint.target, "batch lookup target", "invalid_argument")
    _, state = endpoint._snapshot()
    result = cas_receipt(state, intent)
    require(result is not None, "batch receipt as of metadata read", "not_found")
    return result


def cas_publish(endpoint, intent):
    validate_intent(intent)
    require(intent["action"] == "push" and intent["target"] == endpoint.target, "batch publish target", "invalid_argument")
    if endpoint._publication is None or endpoint._publication[0] != encoded(intent):
        etag, state = endpoint._snapshot()
        expired = endpoint._expire(state, int(time.time()))
        existing = cas_receipt(state, intent)
        if existing is not None:
            if expired:
                require(endpoint.store.cas_metadata(etag, encoded(state)), "batch expiry conflict", "conflict")
            return existing
        endpoint.preflight(intent)
    _, etag, state, expired = endpoint._publication
    endpoint._publication = None
    expired += endpoint._expire(state, int(time.time()))
    existing = cas_receipt(state, intent)
    if existing is not None:
        if expired:
            require(endpoint.store.cas_metadata(etag, encoded(state)), "batch expiry conflict", "conflict")
        return existing
    cas_guard(state, intent)
    from . import _incremental_sync as sync
    with TemporaryDirectory(prefix="dml-cas-batch-") as tmp:
        tmp = Path(tmp)
        files = endpoint.cache if endpoint.cache is not None else Files(tmp / "data")
        with repository(tmp / "repo", endpoint.map_size, create=True) as repo:
            # Old published closures are validated BEFORE candidate insertion.
            for index, row in enumerate(intent["updates"]):
                namespace = "tags" if row["kind"] == "tag" else "heads"
                old = state[namespace].get(row["name"])
                if old is None:
                    continue
                path = endpoint._load(old, files, tmp, f"old{index}")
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
            for pointer in [*intent["pointers"], {"manifest_sha256": union.digest}]:
                current = manifest(files.path("manifests", pointer["manifest_sha256"]), pointer["manifest_sha256"])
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
    state["receipts"][intent["operation_id"]] = {**intent, "created_at": now}
    data = encoded(state)
    from ._object_store import METADATA_MAX
    require(len(data) <= METADATA_MAX, "batch metadata capacity", "invalid_bounds")
    if endpoint.store.cas_metadata(etag, data):
        return result_for(intent["updates"])
    latest_etag, latest = endpoint._snapshot()
    require(etag is None or latest_etag is not None, "batch metadata disappeared")
    existing = cas_receipt(latest, intent)
    if existing is not None:
        return existing
    cas_guard(latest, intent)
    raise SyncError("conflict", "batch metadata publication")
