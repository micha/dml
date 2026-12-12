"""Typed missing-record sync over filesystem, restricted SSH or executable adapters."""

import argparse
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import re
import sys
import time
from tempfile import TemporaryDirectory

from daggerml import core
from ._sync_files import (COUNT_MAX, TOTAL_MAX, PIECE_MAX, MANIFEST_MAX, MAP_SIZE,
                         Files, SyncError, checked_digest, checked_id,
                         checked_name, encoded, file_hash, read_json, repository, require, save_json)
from ._incremental_files import PROFILE, TAG_PROFILE, Manifest, capture, materialize

COMMAND = PROFILE


def validate_intent(intent):
    require(isinstance(intent, dict), "intent", "invalid_argument")
    if intent.get("profile") == "dml-atomic-sync-v1":
        from ._atomic_sync import validate_intent as validate_batch
        return validate_batch(intent)
    base = {"profile", "action", "target", "ref", "expected", "root", "stream_sha256", "manifest_sha256"}
    action = intent.get("action")
    extra = {"operation_id"} if action == "push" else {"local_repository", "remote_label"}
    tag = intent.get("profile") == TAG_PROFILE
    if tag:
        extra = extra | {"ref_kind"}
    if action == "push" and "force" in intent:
        require(intent["force"] is True, "force flag", "invalid_argument")
        extra = extra | {"force"}
    require(action in ("push", "fetch") and intent.keys() == base | extra
            and intent["profile"] in (PROFILE, TAG_PROFILE)
            and (not tag or intent.get("ref_kind") == "tag"),
            "intent profile/fields", "invalid_argument")
    checked_name(intent["ref"])
    checked_id(intent["expected"], absent=True)
    checked_id(intent["root"])
    checked_digest(intent["stream_sha256"])
    checked_digest(intent["manifest_sha256"])
    validate_ref_target(intent["target"], "tag" if tag else "head")
    if tag and action == "push":
        require(intent["expected"] is None, "tag publication requires absence", "invalid_argument")
    if action == "push":
        checked_name(intent["operation_id"])
        require(not intent.get("force", False) or (not tag and intent["expected"] is not None),
                "force requires an exact head lease", "invalid_argument")
    else:
        checked_name(intent["remote_label"])
        require(isinstance(intent["local_repository"], str) and os.path.isabs(intent["local_repository"]),
                "local repository", "invalid_argument")
    return intent


def validate_target(target):
    require(isinstance(target, dict) and isinstance(target.get("backend"), str), "target", "invalid_argument")
    from .remotes import canonical_target
    backend = target["backend"]
    try:
        canonical_target(backend.encode("ascii"), {key: value for key, value in target.items() if key != "backend"})
    except UnicodeError as error:
        raise SyncError("invalid_argument", "backend") from error
    return target


def validate_ref_target(target, ref_kind="head"):
    validate_target(target)
    require(ref_kind in ("head", "tag"), "ref kind", "invalid_argument")
    return target


def prepare_capabilities(target, args, ref_kind, force=False):
    """Narrow executable-tag exception: negotiate/clean-close before capture.

    Callers validate ALL local operands first. This exchange never reserves a
    ref or a metadata ETag; execution independently revalidates the endpoint.
    No operation cache is supplied and capability checks do not create one.
    """
    validate_ref_target(target, ref_kind)
    if force or ref_kind == "tag" and target["backend"] not in ("filesystem", "ssh"):
        with endpoint(target, args) as remote:
            check_capabilities(remote.capabilities(), ref_kind)
            if force:
                require("force_push" in getattr(remote, "features", ()), "force push capability", "unsupported_profile")


def ref_fields(ref_kind):
    require(ref_kind in ("head", "tag"), "ref kind", "invalid_argument")
    return {"profile": TAG_PROFILE, "ref_kind": "tag"} if ref_kind == "tag" else {"profile": PROFILE}


def _validate_builtin_target(target):
    kind = target.get("backend")
    if kind == "filesystem":
        require(target.keys() == {"backend", "repository"} and isinstance(target["repository"], str)
                and os.path.isabs(target["repository"]), "filesystem target", "invalid_argument")
    elif kind == "ssh":
        require(target.keys() == {"backend", "host"} and isinstance(target["host"], str)
                and re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,252}", target["host"]),
                "SSH target", "invalid_argument")
    elif kind == "s3":
        require(target.keys() == {"backend", "bucket", "prefix", "region"}, "S3 target", "invalid_argument")
        bucket, prefix, region = (target[name] for name in ("bucket", "prefix", "region"))
        require(isinstance(bucket, str) and re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", bucket)
                and ".." not in bucket and not re.fullmatch(r"(?:[0-9]+\.){3}[0-9]+", bucket)
                and not bucket.startswith(("xn--", "sthree-", "amzn-s3-demo-"))
                and not bucket.endswith(("-s3alias", "--ol-s3", ".mrap", "--x-s3", "--table-s3"))
                and isinstance(prefix, str) and 1 <= len(prefix) <= 877
                and isinstance(region, str) and re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)+", region),
                "S3 target", "invalid_argument")
        try:
            for part in prefix.split("/"):
                checked_name(part)
        except SyncError as error:
            raise SyncError("invalid_argument", "S3 target") from error
    else:
        raise SyncError("unsupported_profile", "target")
    return target


def native_capability():
    require(all(hasattr(core, name) for name in (
        "repo_import_file_tracking", "txn_export_record_file",
        "repo_import_incremental_file_expected_receipt", "repo_lookup_incremental_file_push_receipt",
        "repo_import_file_tracking_tag", "repo_import_incremental_file_tag_receipt",
        "repo_lookup_incremental_file_tag_push_receipt")),
            "native capability", "unsupported_profile")


def capabilities(identity, *, typed_refs=False):
    result = {"profile": PROFILE, "inventory_scope": "typed-sha256", "identity": identity, "piece_max": PIECE_MAX,
              "manifest_max": MANIFEST_MAX, "count_max": COUNT_MAX, "total_max": TOTAL_MAX}
    if typed_refs:
        result["ref_kinds"] = ["head", "tag"]
    return result


def check_capabilities(caps, ref_kind="head"):
    require(isinstance(caps, dict) and isinstance(caps.get("identity"), str), "capabilities", "unsupported_profile")
    checked_digest(caps["identity"])
    typed = "ref_kinds" in caps
    require(caps == capabilities(caps["identity"], typed_refs=typed)
            and (ref_kind == "head" or ref_kind == "tag" and typed), "capabilities", "unsupported_profile")
    return caps


def receiver_identity(path):
    path = Path(path).resolve(strict=True)
    stat = (path / "data.mdb").stat()
    return hashlib.sha256(encoded([str(path), stat.st_dev, stat.st_ino])).hexdigest()


class LocalEndpoint:
    features = ("force_push", "receipt_expiry", "atomic_batch", "reachable_recovery", "native_gc", "staging_admin")

    def __init__(self, path, map_size=MAP_SIZE, *, repo_handle=None, receipt_ttl_seconds=0):
        self.path = Path(path).resolve(strict=True)
        self.map_size = map_size
        self.repo_handle = repo_handle
        from ._push_receipts import epoch
        self.receipt_ttl_seconds = epoch(receipt_ttl_seconds)
        self.files = Files(self.path / ".dml-incremental-sync-v1")
        self.scope = None

    def set_scope(self, stream_hash):
        self.scope = checked_digest(stream_hash)

    def scoped_files(self, kind):
        require(kind in ("pieces", "manifests"), "file kind", "invalid_argument")
        return self.files

    def capabilities(self):
        native_capability()
        with repository(self.path, self.map_size, repo_handle=self.repo_handle):
            pass
        return capabilities(receiver_identity(self.path), typed_refs=True)

    batch_max = 256

    def has(self, kind, digest, size=None):
        return self.scoped_files(kind).has(kind, digest, size)

    def has_batch(self, kind, items):
        require(0 < len(items) <= self.batch_max, "inventory batch", "invalid_bounds")
        return [self.has(kind, digest, size) for digest, size in items]

    def put(self, kind, digest, size, stream):
        self.scoped_files(kind).put(kind, digest, size, stream)

    def get(self, kind, digest, stream, size=None):
        return self.scoped_files(kind).get(kind, digest, stream, size)

    def select(self, ref, root):
        return self._select(ref, root, "head")

    def select_tag(self, ref, root):
        return self._select(ref, root, "tag")

    def _select(self, ref, root, ref_kind):
        checked_name(ref)
        manifest = capture(self.path, checked_id(root), self.files, self.map_size, ref, ref_kind,
                           repo_handle=self.repo_handle)
        self.set_scope(manifest.stream_hash)
        return {"manifest_sha256": manifest.digest, "root": manifest.root,
                "stream_sha256": manifest.stream_hash}

    def preflight(self, intent):
        # External staging cannot repair native published rows; final native
        # publication validates that old closure before any object insertion.
        validate_intent(intent)

    def inventory(self, digest):
        from ._atomic_sync import manifest as read_manifest
        manifest = read_manifest(self.files.path("manifests", digest), digest)
        materialize(self.path, self.files, manifest, self.map_size, repo_handle=self.repo_handle)

    def select_batch(self, updates):
        from ._atomic_sync import local_select
        return local_select(self, updates)

    def preflight_batch(self, intent):
        validate_intent(intent)

    def lookup_batch(self, intent):
        from ._atomic_sync import local_lookup
        return local_lookup(self, intent)

    def publish_batch(self, intent):
        from ._atomic_sync import local_publish
        return local_publish(self, intent)

    def recover_fetch(self, intent):
        """Trusted filesystem recovery may read an exact retained native root.

        The wire uses recover_select instead: saved caller state is not authority
        to read an unreachable root. Neither path adopts a moving current ref.
        """
        validate_intent(intent)
        require(intent["action"] == "fetch", "recovery action", "invalid_argument")
        digest = intent["manifest_sha256"]
        batch = intent["profile"] == "dml-atomic-sync-v1"
        if not self.files.has("manifests", digest):
            if batch:
                from ._atomic_sync import capture_batch
                recovered = capture_batch(self.path, intent["updates"], self.files, self.map_size,
                                          repo_handle=self.repo_handle)
                require(all(recovered[key] == intent[key] for key in recovered), "batch recovery selection")
            else:
                capture(self.path, checked_id(intent["root"]), self.files, self.map_size,
                        ref_kind=intent.get("ref_kind", "head"), repo_handle=self.repo_handle)
        from ._atomic_sync import manifest as read_manifest
        manifest = read_manifest(self.files.path("manifests", digest), digest)
        manifest.check_intent(intent)
        if any(not self.files.has("pieces", piece, size) for piece, size in manifest.rows()):
            materialize(self.path, self.files, manifest, self.map_size, repo_handle=self.repo_handle)

    def recover_select(self, ref_kind, ref, root, stream_sha256, manifest_sha256, updates=None):
        """Rebuild only roots authorized by live heads/tags in the export snapshot."""
        checked_digest(stream_sha256)
        checked_digest(manifest_sha256)
        self._check_maintenance_handle()
        if updates is not None:
            from ._atomic_sync import capture_batch, validate_updates
            require(ref_kind is None and ref is None and root is None, "batch recovery fields", "invalid_argument")
            validate_updates(updates, tracking=True)
            result = capture_batch(self.path, updates, self.files, self.map_size,
                                   repo_handle=self.repo_handle, reachable_only=True)
        else:
            require(ref_kind in ("head", "tag"), "recovery ref kind", "invalid_argument")
            checked_name(ref)
            manifest = capture(self.path, checked_id(root), self.files, self.map_size,
                               ref_kind=ref_kind, repo_handle=self.repo_handle, reachable_only=True)
            result = {"root": manifest.root, "manifest_sha256": manifest.digest,
                      "stream_sha256": manifest.stream_hash}
        require(result["stream_sha256"] == stream_sha256 and result["manifest_sha256"] == manifest_sha256,
                "changed recovery selection", "invalid_state")
        self.set_scope(result["stream_sha256"])
        return result

    def _check_maintenance_handle(self):
        if self.repo_handle is None:
            from ._porcelain import _check_not_open
            from ._porcelain_errors import InvalidStateError
            try:
                _check_not_open(self.path)
            except InvalidStateError as error:
                raise SyncError("invalid_state", "physical repository is already open") from error

    @contextmanager
    def _maintenance_repository(self, *, read_only=False):
        self._check_maintenance_handle()
        if read_only and self.repo_handle is None:
            handle = core.repo_open_readonly(self.path)
            try:
                yield handle
            finally:
                core.repo_close(handle)
        else:
            with repository(self.path, self.map_size, repo_handle=self.repo_handle) as handle:
                yield handle

    def gc_inspect(self):
        with self._maintenance_repository(read_only=True) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                report, stats = core.txn_check_integrity(txn), core.txn_stats(txn)
                damage = ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges",
                          "broken_unreachable_edges", "broken_unreachable_objects")
                return {"report": report, "stats": stats, "clean": not any(report[key] for key in damage)}
            finally:
                core.txn_abort(txn)

    def gc_collect(self):
        # The core rechecks integrity and roots inside this serialized writer;
        # an earlier read-only inspection is never a deletion plan.
        with self._maintenance_repository() as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                removed = core.txn_collect_garbage(txn)
                core.txn_commit(txn)
                return {"removed": removed}
            finally:
                core.txn_abort(txn)

    def staging_inspect(self):
        from ._staging_admin import inspect
        self._check_maintenance_handle()
        return inspect(self.path)

    def staging_cleanup(self, expected, quiescent=True):
        from ._staging_admin import cleanup
        self._check_maintenance_handle()
        checked_digest(expected)
        require(type(quiescent) is bool and quiescent, "staging requires quiescence", "invalid_argument")
        return cleanup(self.path, expected, quiescent)

    def tip(self, ref):
        return self._tip(ref, core.txn_ref_get)

    def tip_tag(self, ref):
        return self._tip(ref, core.txn_tag_get)

    def _tip(self, ref, getter):
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return getter(txn, checked_name(ref).encode("ascii")).hex()
            finally:
                core.txn_abort(txn)

    def list_refs(self):
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return {kind: {name.decode("ascii"): tip.hex() for name, tip in getter(txn)}
                        for kind, getter in (("heads", core.txn_ref_list), ("tags", core.txn_tag_list))}
            finally:
                core.txn_abort(txn)

    def list_heads(self):
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return {name.decode("ascii"): tip.hex() for name, tip in core.txn_ref_list(txn)}
            finally:
                core.txn_abort(txn)

    def delete_head(self, ref, expected):
        """Release only the exact raw head; graph/staging/receipts stay untouched."""
        name, identifier = checked_name(ref).encode("ascii"), checked_id(expected)
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_ref_delete_expected(txn, name, identifier)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def delete_tag(self, ref, expected):
        """Release only the exact raw tag; other rows and staging stay untouched."""
        name, identifier = checked_name(ref).encode("ascii"), checked_id(expected)
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_tag_delete_expected(txn, name, identifier)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def list_receipts(self):
        from ._push_receipts import listing
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return listing((name.decode("ascii"), value)
                               for name, value in core.txn_push_receipt_list(txn))
            finally:
                core.txn_abort(txn)

    def inspect_receipt(self, operation_id):
        from ._push_receipts import inspection
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                value = core.txn_push_receipt_get(txn, checked_name(operation_id).encode("ascii"))
                return inspection(operation_id, value)
            finally:
                core.txn_abort(txn)

    def prune_receipt(self, operation_id, token):
        from ._push_receipts import token_bytes
        name, expected = checked_name(operation_id).encode("ascii"), token_bytes(token)
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_push_receipt_delete_expected(txn, name, expected)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def prune_receipts_older_than(self, cutoff):
        from ._push_receipts import epoch
        cutoff = epoch(cutoff)
        with repository(self.path, self.map_size, repo_handle=self.repo_handle) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                removed = core.txn_push_receipt_prune_older_than(txn, cutoff)
                core.txn_commit(txn)
                return removed
            finally:
                core.txn_abort(txn)

    def lookup(self, intent):
        validate_intent(intent)
        require(intent["action"] == "push", "lookup action", "invalid_argument")
        with repository(self.path, self.map_size) as repo:
            if intent.get("ref_kind") == "tag":
                return core.repo_lookup_incremental_file_tag_push_receipt(
                    repo, intent["operation_id"].encode("ascii"), intent["ref"].encode("ascii"),
                    checked_id(intent["root"]), bytes.fromhex(intent["stream_sha256"])).hex()
            return core.repo_lookup_incremental_file_push_receipt(
                repo, intent["operation_id"].encode("ascii"), intent["ref"].encode("ascii"),
                checked_id(intent["expected"], absent=True), checked_id(intent["root"]),
                bytes.fromhex(intent["stream_sha256"]), intent.get("force", False)).hex()

    def publish(self, intent):
        validate_intent(intent)
        require(intent["action"] == "push", "publish action", "invalid_argument")
        if not self.receipt_ttl_seconds:
            try:
                return self.lookup(intent)
            except core.Error as error:
                if error.args[0] != "not_found":
                    raise
        now = int(time.time())
        manifest = Manifest(self.files.path("manifests", intent["manifest_sha256"]), intent["manifest_sha256"])
        manifest.check_intent(intent)
        with TemporaryDirectory(prefix=".publish-", dir=self.files.directory) as tmp:
            stream = Path(tmp) / "input.dmll"
            # Publication never trusts a prior session's selected scope.
            self.set_scope(intent["stream_sha256"])
            manifest.assemble(self.scoped_files("pieces"), stream)
            with repository(self.path, self.map_size) as repo:
                if intent.get("ref_kind") == "tag":
                    return core.repo_import_incremental_file_tag_receipt(
                        repo, stream, Path(tmp) / "scratch", intent["ref"].encode("ascii"),
                        intent["operation_id"].encode("ascii"), now, self.receipt_ttl_seconds).hex()
                return core.repo_import_incremental_file_expected_receipt(
                    repo, stream, Path(tmp) / "scratch", intent["ref"].encode("ascii"),
                    checked_id(intent["expected"], absent=True), intent["operation_id"].encode("ascii"),
                    intent.get("force", False), now, self.receipt_ttl_seconds).hex()


def recover_remote_fetch(remote, intent):
    """Reconstruct missing wire staging, never conceal corrupt completed files.

    Bindings are checked by resume before this helper. Probe the complete saved
    selection even when a receiving repository/cache already has every record.
    """
    validate_intent(intent)
    require(intent["action"] == "fetch", "recovery action", "invalid_argument")
    if "manifest_sha256" not in intent:
        # CAS selections have independent remote-integrity rules, not native
        # reachable-only staging recovery.
        return
    with TemporaryDirectory(prefix="dml-recovery-probe-") as temporary:
        files = Files(temporary)
        missing = not remote.has("manifests", intent["manifest_sha256"])
        if not missing:
            manifest = _manifest_from_remote(remote, intent["manifest_sha256"], files)
            manifest.check_intent(intent)
            for group in batches(manifest.rows(), getattr(remote, "batch_max", 256)):
                if not all(has_batch(remote, "pieces", group)):
                    missing = True
        if not missing:
            return
    require("reachable_recovery" in getattr(remote, "features", ()),
            "reachable recovery capability", "unsupported_profile")
    batch = intent["profile"] == "dml-atomic-sync-v1"
    result = remote.recover_select(None if batch else intent.get("ref_kind", "head"),
                                   None if batch else intent["ref"], None if batch else intent["root"],
                                   intent["stream_sha256"], intent["manifest_sha256"],
                                   updates=intent["updates"] if batch else None)
    keys = {"roots", "pointers", "manifest_sha256", "stream_sha256"} if batch else {
        "root", "manifest_sha256", "stream_sha256"}
    require(type(result) is dict and result.keys() == keys and
            all(result[key] == intent[key] for key in keys), "changed recovery selection", "invalid_state")


def save_state(state, intent):
    validate_intent(intent)
    save_json(Path(state) / "intent.json", intent, 256 << 10)
    save_json(Path(state) / "seal.json", {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest()})


def load_state(state):
    intent = validate_intent(read_json(Path(state) / "intent.json", 256 << 10))
    seal = read_json(Path(state) / "seal.json")
    require(seal == {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest()}, "changed saved intent", "invalid_state")
    return intent


def bind_state(state, intent, caps, destination_identity=None):
    check_capabilities(caps, intent.get("ref_kind", "head"))
    expected = {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest(),
                "receiver_identity": caps["identity"], "destination_identity": destination_identity}
    path = Path(state) / "binding.json"
    if path.exists():
        require(read_json(path) == expected, "resume identity/intent", "invalid_state")
    else:
        save_json(path, expected)


@contextmanager
def endpoint(target, args, cache=None):
    validate_target(target)
    manifest_cache = getattr(args, "manifest_cache", None)
    require(manifest_cache is None or target["backend"] not in ("filesystem", "ssh"),
            "manifest cache requires CAS store", "invalid_argument")
    if target["backend"] == "filesystem":
        yield LocalEndpoint(target["repository"], args.map_size)
    elif target["backend"] == "ssh":
        from ._incremental_ssh import SSHEndpoint
        with SSHEndpoint(target["host"], args.ssh_config, args.timeout,
                         ssh_command=getattr(args, "ssh_command", ("ssh",))) as remote:
            yield remote
    else:
        from .remote_adapter import open_adapter
        runtime_options = getattr(args, "runtime_options", {})
        with open_adapter(target["backend"], {key: value for key, value in target.items() if key != "backend"},
                          runtime_options, args.timeout, args.map_size, cache, manifest_cache) as remote:
            yield remote


def _manifest_from_remote(remote, digest, files):
    if not files.has("manifests", digest):
        files.directory.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(prefix=".manifest-", dir=files.directory) as tmp:
            path = Path(tmp) / "manifest"
            with path.open("wb") as out:
                remote.get("manifests", digest, out)
            actual, size = file_hash(path, MANIFEST_MAX)
            require(actual == digest, "manifest digest")
            with path.open("rb") as source:
                files.put("manifests", digest, size, source)
    from ._atomic_sync import manifest as read_manifest
    return read_manifest(files.path("manifests", digest), digest)


def batches(rows, maximum=256):
    from itertools import islice
    require(type(maximum) is int and 0 < maximum <= 256, "batch maximum", "invalid_bounds")
    iterator = iter(rows)
    while group := list(islice(iterator, maximum)):
        yield group


def has_batch(remote, kind, items):
    method = getattr(remote, "has_batch", None)
    results = method(kind, items) if method is not None else [remote.has(kind, digest, size) for digest, size in items]
    require(isinstance(results, list) and len(results) == len(items)
            and all(type(value) is bool for value in results), "availability batch shape", "protocol_error")
    return results


def _copy_push(remote, files, manifest, budget=None):
    remote.set_scope(manifest.stream_hash)
    # Manifest negotiation is bounded/disk-backed. Native inventory copies
    # durable verified frames and ends its read snapshot BEFORE this reply.
    if not remote.has("manifests", manifest.digest, manifest.size):
        with manifest.path.open("rb") as source:
            remote.put("manifests", manifest.digest, manifest.size, source)
    remote.inventory(manifest.digest)
    sent = 0
    for group in batches(manifest.rows(), getattr(remote, "batch_max", 256)):
        available = has_batch(remote, "pieces", group)
        for (digest, size), exists in zip(group, available):
            require(files.has("pieces", digest, size), "local capture")
            if exists:
                continue
            if budget is not None and sent >= budget:
                raise SyncError("paused", "piece budget (resume with the same state)")
            with files.path("pieces", digest).open("rb") as source:
                remote.put("pieces", digest, size, source)
            sent += 1
    if not remote.has("manifests", manifest.digest, manifest.size):
        with manifest.path.open("rb") as source:
            remote.put("manifests", manifest.digest, manifest.size, source)


def _copy_fetch(remote, files, manifest, budget=None):
    remote.set_scope(manifest.stream_hash)
    received = 0
    for digest, size in manifest.rows():
        if files.has("pieces", digest, size):
            continue
        if budget is not None and received >= budget:
            raise SyncError("paused", "piece budget (resume with the same state)")
        with TemporaryDirectory(prefix=".receive-", dir=files.directory) as tmp:
            path = Path(tmp) / "piece"
            with path.open("wb") as out:
                remote.get("pieces", digest, out, size)
            with path.open("rb") as source:
                files.put("pieces", digest, size, source)
        received += 1


def resume(state, args, lookup=False, *, local_handle=None, expected_remote=None):
    from ._state_admin import lifecycle, lifecycle_class
    intent = load_state(state)
    if lookup:
        return _resume(state, args, lookup=True, local_handle=local_handle, expected_remote=expected_remote)
    previous = lifecycle_class(state, intent)
    lifecycle(state, intent, "outcome_unknown" if previous == "outcome_unknown" else "paused")
    try:
        result = _resume(state, args, local_handle=local_handle, expected_remote=expected_remote)
    except BaseException as error:
        current = lifecycle_class(state, intent)
        if current != "outcome_unknown":
            lifecycle(state, intent, "paused" if getattr(error, "status", None) == "paused" else "pre_mutation_failed")
        raise
    # Porcelain still owes definition/ALL-tracking CAS after the clean ACK.
    lifecycle(state, intent, "paused" if (Path(state) / "porcelain.json").exists() else "completed")
    return result


def _resume(state, args, lookup=False, *, local_handle=None, expected_remote=None):
    intent = load_state(state)
    if intent["profile"] == "dml-atomic-sync-v1":
        from ._atomic_sync import resume as resume_batch
        return resume_batch(state, args, lookup=lookup, local_handle=local_handle, expected_remote=expected_remote)
    native_capability()
    files = Files(Path(state) / "data")
    with endpoint(intent["target"], args, files) as remote:
        caps = check_capabilities(remote.capabilities(), intent.get("ref_kind", "head"))
        require(not intent.get("force", False) or "force_push" in getattr(remote, "features", ()),
                "force push capability", "unsupported_profile")
        dest_identity = None
        if intent["action"] == "fetch":
            require(not lookup, "lookup requires push", "invalid_argument")
            local = LocalEndpoint(intent["local_repository"], args.map_size, repo_handle=local_handle)
            dest_identity = local.capabilities()["identity"]
        bind_state(state, intent, caps, dest_identity)
        if lookup:
            return remote.lookup(intent)
        if intent["action"] == "push":
            # Explicit retry may acknowledge historical publication without any
            # source capture, current head or graph read. No auto-resubmission
            # follows an ambiguous final reply.
            try:
                return remote.lookup(intent)
            except core.Error as error:
                if error.args[0] != "not_found":
                    raise
            except SyncError as error:
                if error.status != "not_found":
                    raise
            manifest = Manifest(files.path("manifests", intent["manifest_sha256"]), intent["manifest_sha256"])
            manifest.check_intent(intent)
            remote.preflight(intent)
            _copy_push(remote, files, manifest, args.piece_budget)
            from ._state_admin import lifecycle
            lifecycle(state, intent, "outcome_unknown")
            return remote.publish(intent)
        # Filesystem recovery trusts the retained root; wire recovery separately
        # requires live-head/tag reachability and exact saved stream identity.
        recover = getattr(remote, "recover_fetch", None)
        if recover is not None:
            recover(intent)
        manifest = _manifest_from_remote(remote, intent["manifest_sha256"], files)
        manifest.check_intent(intent)
        materialize(intent["local_repository"], files, manifest, args.map_size, repo_handle=local_handle)
        _copy_fetch(remote, files, manifest, args.piece_budget)
        # Native/local reuse must not conceal missing or corrupt selected
        # source staging. This is control/checksum I/O, never old body GETs.
        require(remote.has("manifests", manifest.digest, manifest.size), "missing selected source manifest")
        for group in batches(manifest.rows(), getattr(remote, "batch_max", 256)):
            require(all(has_batch(remote, "pieces", group)), "missing selected source piece")
    # No network activity while the native destination write transaction exists.
    with TemporaryDirectory(prefix=".import-", dir=state) as tmp:
        stream = Path(tmp) / "input.dmll"
        manifest.assemble(files, stream)
        with repository(intent["local_repository"], args.map_size, repo_handle=local_handle) as repo:
            tag = intent.get("ref_kind") == "tag"
            if expected_remote is None:
                importer = core.repo_import_file_tracking_tag if tag else core.repo_import_file_tracking
                extra = ()
            else:
                importer = (core.repo_import_file_tracking_tag_remote_expected if tag
                            else core.repo_import_file_tracking_remote_expected)
                extra = tuple(expected_remote)
            from ._state_admin import lifecycle
            lifecycle(state, intent, "outcome_unknown")
            return importer(
                repo, stream, Path(tmp) / "scratch", intent["remote_label"].encode("ascii"),
                intent["ref"].encode("ascii"), checked_id(intent["expected"], absent=True), *extra).hex()


def target_arguments(command):
    command.add_argument("--backend", required=True, help="filesystem, ssh, or dml-remote-BACKEND on PATH")
    command.add_argument("--target-json", help="JSON target object without backend or runtime options")
    command.add_argument("--repository", help="filesystem remote's existing repository")
    command.add_argument("--host", help="SSH alias; identity, port and user belong in trusted SSH configuration")
    command.add_argument("--bucket")
    command.add_argument("--prefix")
    command.add_argument("--region")


def target_from_args(args):
    values = {name: getattr(args, name) for name in ("repository", "host", "bucket", "prefix", "region")}
    if args.target_json is not None:
        from ._sync_files import decoded
        require(all(value is None for value in values.values()), "mixed target operands", "invalid_argument")
        target = decoded(args.target_json.encode("ascii"))
        require(isinstance(target, dict) and "backend" not in target, "target object", "invalid_argument")
        return validate_target({"backend": args.backend, **target})
    used = {"filesystem": {"repository"}, "ssh": {"host"}, "s3": {"bucket", "prefix", "region"}}.get(args.backend)
    require(used is not None, "plugin requires --target-json", "invalid_argument")
    require(all((value is not None) == (name in used) for name, value in values.items()),
            "target fields", "invalid_argument")
    target = {"backend": args.backend, **{name: values[name] for name in used}}
    if args.backend == "filesystem":
        target["repository"] = str(Path(target["repository"]).resolve(strict=True))
    return validate_target(target)


def id_text(text):
    if re.fullmatch(r"[0-9a-fA-F]{32}", text):
        return text.lower()
    raise argparse.ArgumentTypeError("expected a 32-digit hexadecimal commit ID")


def expectation(text):
    return None if text == "absent" else id_text(text)


def positive(text):
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--map-size", type=positive, default=MAP_SIZE,
                        help=f"explicit local LMDB map capacity in bytes (default {MAP_SIZE}; no auto-growth)")
    parser.add_argument("--ssh-config", help="trusted runtime OpenSSH config; never copied into saved intent")
    from ._sync_files import timeout
    parser.add_argument("--timeout", type=timeout, default=120.0)
    parser.add_argument("--piece-budget", type=positive, help="pause after at most this many new payload pieces")
    parser.add_argument("--manifest-cache", help="explicit CAS-store verified control-manifest cache; never saved in intent")
    parser.add_argument("--runtime-option", action="append", default=[], metavar="KEY=JSON",
                        help="ephemeral adapter option (JSON value); never saved in intent")
    commands = parser.add_subparsers(dest="command", required=True)
    prepare = commands.add_parser("prepare", help="capture immutable source and save exact push intent offline")
    prepare.add_argument("source")
    prepare.add_argument("source_id", type=id_text)
    prepare.add_argument("state")
    prepare.add_argument("ref")
    prepare.add_argument("expected", type=expectation)
    prepare.add_argument("operation_id")
    target_arguments(prepare)
    prepare.add_argument("--ref-kind", choices=("head", "tag"), default="head")
    prepare.add_argument("--force", action="store_true")
    fetch = commands.add_parser("fetch", help="capture selected remote head, then receive only a local tracking ref")
    fetch.add_argument("state")
    fetch.add_argument("source_id", type=id_text)
    fetch.add_argument("local_repository")
    fetch.add_argument("remote_label")
    fetch.add_argument("ref")
    fetch.add_argument("expected", type=expectation)
    target_arguments(fetch)
    fetch.add_argument("--ref-kind", choices=("head", "tag"), default="head")
    for name in ("push", "resume", "lookup"):
        commands.add_parser(name).add_argument("state")
    tip = commands.add_parser("tip", help="observe a remote head ID, not a reservation or closure scan")
    tip.add_argument("ref")
    target_arguments(tip)
    tip.add_argument("--ref-kind", choices=("head", "tag"), default="head")
    serve = commands.add_parser("serve", help="restricted fixed-repository incremental-sync-v1 SSH endpoint")
    serve.add_argument("repository")
    from ._push_receipts import duration
    serve.add_argument("--receipt-ttl", type=duration, default=0)
    args = parser.parse_args(argv)
    try:
        from ._sync_files import decoded
        args.runtime_options = {}
        for option in args.runtime_option:
            key, separator, value = option.partition("=")
            require(separator and key and key not in args.runtime_options, "runtime option", "invalid_argument")
            args.runtime_options[key] = decoded(value.encode("ascii"))
        native_capability()
        if args.command == "serve":
            require(args.manifest_cache is None, "manifest cache requires S3", "invalid_argument")
            from ._incremental_ssh import serve
            serve(args.repository, args.map_size, receipt_ttl_seconds=args.receipt_ttl)
            return 0
        if args.command == "prepare":
            target = validate_ref_target(target_from_args(args), args.ref_kind)
            require(args.ref_kind == "head" or args.expected is None, "tag publication requires absence", "invalid_argument")
            require(args.manifest_cache is None or target["backend"] not in ("filesystem", "ssh"),
                    "manifest cache requires CAS store", "invalid_argument")
            checked_name(args.ref)
            checked_name(args.operation_id)
            checked_id(args.source_id)
            checked_id(args.expected, absent=True)
            state = Path(args.state)
            require(not state.exists(), "fresh state directory", "invalid_state")
            require(not args.force or args.ref_kind == "head" and args.expected is not None,
                    "force requires an exact head lease", "invalid_argument")
            prepare_capabilities(target, args, args.ref_kind, args.force)
            state.mkdir()
            manifest = capture(args.source, checked_id(args.source_id), Files(state / "data"), args.map_size,
                               ref_kind=args.ref_kind)
            intent = {**ref_fields(args.ref_kind), "action": "push", "target": target, "ref": args.ref,
                      "expected": args.expected, "root": manifest.root, "stream_sha256": manifest.stream_hash,
                      "manifest_sha256": manifest.digest, "operation_id": args.operation_id,
                      **({"force": True} if args.force else {})}
            save_state(state, intent)
            result = manifest.root
        elif args.command == "fetch":
            target = validate_ref_target(target_from_args(args), args.ref_kind)
            require(args.manifest_cache is None or target["backend"] not in ("filesystem", "ssh"),
                    "manifest cache requires CAS store", "invalid_argument")
            checked_name(args.ref)
            checked_name(args.remote_label)
            state = Path(args.state)
            require(not state.exists(), "fresh state directory", "invalid_state")
            with endpoint(target, args) as remote:
                caps = remote.capabilities()
                check_capabilities(caps, args.ref_kind)
                state.mkdir()
                selector = remote.select_tag if args.ref_kind == "tag" else remote.select
                selection = selector(args.ref, args.source_id)
                require(selection["root"] == args.source_id, "source", "invalid_state")
                intent = {**ref_fields(args.ref_kind), "action": "fetch", "target": target, "ref": args.ref,
                          "expected": args.expected, **selection,
                          "local_repository": str(Path(args.local_repository).resolve(strict=True)),
                          "remote_label": args.remote_label}
                save_state(state, intent)
                local = LocalEndpoint(intent["local_repository"], args.map_size)
                bind_state(state, intent, caps, local.capabilities()["identity"])
            result = resume(state, args)
        elif args.command == "tip":
            with endpoint(validate_ref_target(target_from_args(args), args.ref_kind), args) as remote:
                caps = remote.capabilities()
                check_capabilities(caps, args.ref_kind)
                result = (remote.tip_tag if args.ref_kind == "tag" else remote.tip)(args.ref)
        else:
            if args.command == "push":
                require(load_state(args.state)["action"] == "push", "push state", "invalid_argument")
            result = resume(args.state, args, lookup=args.command == "lookup")
        print(result)
    except core.Error as error:
        print(f"repository: {error.args[0]}", file=sys.stderr)
        return 1
    except (SyncError, OSError, ValueError, UnicodeError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
