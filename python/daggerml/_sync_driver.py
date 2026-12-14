"""Bounded host IO interpreter for the native transport-neutral sync driver."""

from contextlib import contextmanager
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from . import core
from ._sync_files import Files, SyncError, checked_id, decoded, encoded, require, repository
from ._incremental_files import CanonicalManifest, materialize, native_manifest


def protocol(remote):
    if hasattr(remote, "store"):
        return "cas-store"
    return "repository" if hasattr(remote, "session") else "ssh"


def _capabilities(remote):
    if hasattr(remote, "store"):
        return remote._driver_capabilities()
    caps = remote.capabilities()
    return remote.session.caps if hasattr(remote, "session") else caps


@contextmanager
def _attempt_hook(handle, sequence, remote):
    session = getattr(remote, "session", None)
    if session is None and hasattr(remote, "store"):
        session = getattr(remote.store, "session", None)
    outcome = getattr(session if session is not None else remote, "outcome", None)
    owner, attribute = (outcome, "on_attempt") if outcome is not None else (remote, "_driver_attempt")
    previous = getattr(owner, attribute, None)
    require(previous is None, "nested publication attempt hook", "invalid_state")
    def attempt():
        native_manifest(core.sync_driver_event, handle, sequence, "attempt")
    setattr(owner, attribute, attempt)
    try:
        # Subprocess bridges signal at the first possible request write, after
        # complete framing/operand validation, not merely callback entry.
        yield attempt if outcome is None else lambda: None
    finally:
        setattr(owner, attribute, previous)


def _close_events(handle, sequence, remote, clean):
    session = getattr(remote, "session", None)
    if session is None and hasattr(remote, "store"):
        session = getattr(remote.store, "session", None)
    if session is None:
        session = remote
    process = getattr(session, "process", None)
    # wait()/poll() establish returncode; a failed cleanup without reaping must
    # never be reported as a completed session. In-process endpoints own no child.
    reaped = process is None or process.returncode is not None
    if not reaped:
        raise SyncError("transport_error", "sync child was not reaped")
    core.sync_driver_event(handle, sequence, "closed", close_ack=clean, eof=clean,
                           exit_ok=clean, reaped=True)
    try:
        core.sync_driver_event(handle, sequence, "finish")
    except BaseException as error:
        try:
            error.remote_acknowledged = core.sync_driver_next(handle)["acknowledged"]
        except BaseException as inspection_error:
            error.cleanup_error = inspection_error
        raise


def _execute(handle, remote, files, args, *, intent=None, local_handle=None, close=None, batch_result=False):
    """Execute exactly the pending native action, without transfer decisions."""
    scalar = intent is not None and not batch_result and len(intent["updates"]) == 1 and intent["updates"][0]["op"] != "delete"
    def result_copy(value):
        from ._atomic_sync import result_for
        expected = result_for(intent["updates"])
        require(value == (intent["updates"][0]["target"] if scalar else expected),
                "receipt returned a different selection")
        return expected
    result = None
    while True:
        action = native_manifest(core.sync_driver_next, handle)
        kind, sequence = action["kind"], action["sequence"]
        event = "complete"
        values = {}
        rows = [(digest.hex(), size) for _, _, digest, size in action["rows"]]
        if kind in ("done", "local_ready"):
            if action["failure"] != "ok":
                raise SyncError(action["failure"], "native sync session")
            return decoded(action["selection"]) if action["selection"] is not None else result
        if kind == "paused":
            raise SyncError("paused", "piece budget (resume with the same state)")
        if kind == "negotiate":
            event, values = "capabilities", {"bytes": encoded(_capabilities(remote))}
        elif kind == "select":
            if protocol(remote) != "cas-store":
                request = decoded(action["selection"])
                selected = remote.select_batch(request["updates"])
                event, values = "selected", {"bytes": encoded(selected)}
        elif kind == "lookup":
            try:
                result = result_copy((remote.lookup if scalar else remote.lookup_batch)(intent))
            except (core.Error, SyncError) as error:
                status = error.args[0] if isinstance(error, core.Error) else error.status
                if status != "not_found":
                    raise
                event = "not_found"
            else:
                event = "found"
        elif kind == "snapshot":
            etag, metadata = remote._driver_snapshot()
            event, values = "metadata", {"bytes": metadata, "etag": None if etag is None else etag.encode("ascii")}
        elif kind == "preflight":
            remote.preflight_batch(intent)
        elif kind == "recover":
            recover = getattr(remote, "recover_fetch", None)
            if recover is not None:
                recover(intent)
        elif kind == "get_manifest":
            from ._incremental_sync import _manifest_from_remote
            _manifest_from_remote(remote, rows[0][0], files)
        elif kind == "materialize":
            manifest = CanonicalManifest(action["path"])
            materialize(intent["local"]["repository"], files, manifest, args.map_size, repo_handle=local_handle)
        elif kind in ("get_pack_index", "get_pack"):
            pack, = action["packs"]
            fetched = remote.fetch(pack["sha256"], pack["size"], action["ranged"],
                                   action["range_start"], action["range_end"], action["path"])
            require(fetched is None or fetched is False, "packed fetch result", "protocol_error")
            if fetched is False:
                event, values = "failure", {"failure": "not_found"}
        elif kind == "probe":
            if action["packs"]:
                available = remote.available(action["packs"])
            else:
                from ._incremental_sync import has_batch
                available = ([remote.has("manifests", digest, size or None) for digest, size in rows]
                             if action["manifest"] else has_batch(remote, "pieces", rows))
            event, values = "available", {"available": tuple(available)}
        elif kind == "stage":
            if action["packs"]:
                pack, = action["packs"]
                with _attempt_hook(handle, sequence, remote) as attempt:
                    attempt()
                    values = {"created": remote.put(pack, action["path"])}
            else:
                digest, size = rows[0]
                with open(action["path"], "rb") as source:
                    remote.put("manifests" if action["manifest"] else "pieces", digest, size, source)
        elif kind == "get_piece":
            digest, size = rows[0]
            files.directory.mkdir(parents=True, exist_ok=True)
            with TemporaryDirectory(prefix=".receive-", dir=files.directory) as temporary:
                path = Path(temporary) / "piece"
                with path.open("wb") as output:
                    remote.get("pieces", digest, output, size)
                with path.open("rb") as source:
                    files.put("pieces", digest, size, source)
        elif kind == "inventory":
            manifest = CanonicalManifest(action["path"])
            remote.set_scope(manifest.stream_hash)
            remote.inventory(manifest.digest)
        elif kind == "publish":
            with _attempt_hook(handle, sequence, remote) as attempt:
                if protocol(remote) == "cas-store":
                    attempt()
                    published = remote._driver_publish(action["metadata"], action["etag"])
                    event = "complete" if published else "not_found"
                    if published:
                        from ._atomic_sync import result_for
                        result = result_for(intent["updates"])
                else:
                    result = result_copy((remote.publish if scalar else remote.publish_batch)(intent))
                    event = "complete" if core.sync_driver_next(handle)["attempted"] else "found"
        elif kind == "close":
            try:
                if close is not None:
                    close()
            except BaseException as error:
                try:
                    _close_events(handle, sequence, remote, False)
                except BaseException as cleanup_error:
                    error.cleanup_error = cleanup_error
                raise
            _close_events(handle, sequence, remote, True)
            continue
        else:
            raise SyncError("protocol_error", "unknown native sync action " + kind)
        native_manifest(core.sync_driver_event, handle, sequence, event, **values)


def _report_failure(handle, error):
    try:
        action = core.sync_driver_next(handle)
        status = getattr(error, "status", error.args[0] if isinstance(error, core.Error) else "transport_error")
        if action["kind"] in ("local_ready", "done", "paused") or status == "paused":
            return
        supported = {"invalid_argument", "invalid_bounds", "unsupported_profile", "conflict", "not_found",
                     "integrity_error", "resource_error", "transport_error", "protocol_error", "permission_denied",
                     "cancelled", "core_error"}
        from .remote_adapter import _RemoteError as AdapterRejection
        from ._sync_ssh import _RemoteError as SSHRejection
        definite = isinstance(error, (AdapterRejection, SSHRejection, core.Error)) or status == "conflict"
        if action["kind"] == "publish" and action["attempted"] and definite:
            # Preserve service diagnostics when already projected; raw core or
            # wire-only statuses retain their original exception separately.
            failure = status if status in supported and status != "ok" else "core_error"
            core.sync_driver_event(handle, action["sequence"], "not_found", failure=failure)
        elif isinstance(error, KeyboardInterrupt):
            core.sync_driver_event(handle, action["sequence"], "cancel")
        else:
            core.sync_driver_event(handle, action["sequence"], "failure",
                                   failure=status if status in supported else "transport_error")
    except BaseException as cleanup_error:
        error.cleanup_error = cleanup_error


def transfer(remote, files, manifest, push, budget=None):
    handle = native_manifest(core.sync_driver_open, None, files.directory,
        protocol=protocol(remote), manifest_path=manifest.path, push=push, piece_budget=budget,
        batch_max=getattr(remote, "batch_max", 256))
    try:
        _execute(handle, remote, files, None)
    except BaseException as error:
        _report_failure(handle, error)
        raise
    finally:
        core.sync_driver_close(handle)


def select_scalar(remote, kind, name, root, target):
    selected = select(remote, [{"kind": kind, "name": name, "op": "put", "expected": None,
                                "target": root}], target)
    if selected["stream_sha256"] is None:
        return {"root": selected["roots"][0], "manifest_sha256": None, "stream_sha256": None}
    pointer, = selected["pointers"]
    return {key: pointer[key] for key in ("root", "manifest_sha256", "stream_sha256")}


def select(remote, updates, target, *, files=None):
    """Select exact requested roots through the same native action machine."""
    def transport():
        if hasattr(remote, "store"):
            return getattr(remote.store, "session", None)
        return getattr(remote, "session", remote if hasattr(remote, "process") else None)
    def close():
        session = transport()
        if session is not None:
            session.__exit__(None, None, None)
    with TemporaryDirectory(prefix="dml-driver-select-") as temporary:
        # Resolve only our new private scratch root, never caller-owned files.
        files = Files(Path(temporary).resolve(strict=True) / "data") if files is None else files
        files.directory.mkdir(parents=True, exist_ok=True)
        handle = native_manifest(core.sync_driver_open, None, files.directory,
            protocol=protocol(remote), selection=encoded({"op": "select_batch", "updates": updates}),
            target=encoded(target), batch_max=getattr(remote, "batch_max", 256))
        try:
            return _execute(handle, remote, files, None, close=close)
        except BaseException as error:
            _report_failure(handle, error)
            try:
                session = transport()
                if session is not None and not session.closed:
                    session.__exit__(*sys.exc_info())
                action = core.sync_driver_next(handle)
                if action["kind"] == "close":
                    _close_events(handle, action["sequence"], remote, False)
            except BaseException as cleanup_error:
                error.cleanup_error = cleanup_error
            if isinstance(error, SyncError) and error.status == "conflict":
                # Preserve the existing private transport/CLI status family;
                # the direct public C/Python service still reports conflict.
                converted = SyncError("invalid_state", "source selection")
                if hasattr(error, "cleanup_error"):
                    converted.cleanup_error = error.cleanup_error
                raise converted from error
            raise
        finally:
            core.sync_driver_close(handle)


def _integrate_push(intent, args, local_handle):
    """Guard the definition and ALL tracking rows in one post-ACK writer."""
    local = intent["local"]
    if local is None or local["definition"] is None:
        return  # Explicit low-level CLI plans do not publish local tracking.
    from .remotes import canonical_target
    definition = local["definition"]
    backend = definition["backend"].encode("ascii")
    expected = backend, canonical_target(backend, definition["target"])
    rows = [(core.REF_TAG if row["kind"] == "tag" else core.REF_HEAD,
             row["name"].encode("ascii"), checked_id(guard["expected"], absent=True),
             core.TRACKING_KEEP if row["op"] == "delete" else core.TRACKING_PUT,
             None if row["op"] == "delete" else checked_id(row["target"]))
            for row, guard in zip(intent["updates"], local["tracking_expected"])]
    with repository(local["repository"], args.map_size, repo_handle=local_handle) as repo:
        tx = core.txn_begin(repo, core.TXN_WRITE)
        try:
            core.txn_remote_apply_expected(tx, local["remote_name"].encode("ascii"), expected,
                                           core.REMOTE_KEEP, None, rows)
            core.txn_commit(tx)
        finally:
            core.txn_abort(tx)


def resume(state, args, *, lookup=False, local_handle=None, expected_remote=None, batch_result=False, saved):
    from . import _incremental_sync as sync
    from ._atomic_sync import result_for
    from . import _operation as operation
    intent = saved.intent
    batch_result = batch_result or len(intent["updates"]) != 1 or intent["updates"][0]["op"] == "delete"
    local = intent["local"]
    files = Files(Path(state) / "data")
    context = sync.endpoint(intent["target"], args, files)
    remote = context.__enter__()
    closed = False

    def close():
        nonlocal closed
        closed = True
        context.__exit__(None, None, None)

    handle = None
    try:
        destination = (sync.receiver_identity(local["repository"]).encode("ascii")
                       if intent["action"] == "fetch" else None)
        handle = native_manifest(core.sync_driver_open, encoded(intent), files.directory,
            state_directory=state, protocol=protocol(remote), lookup=lookup,
            piece_budget=args.piece_budget, destination_identity=destination,
            batch_max=getattr(remote, "batch_max", 256),
            repository=local_handle if protocol(remote) == "cas-store" else None,
            pack_cache=getattr(args, "pack_cache", None),
            import_map_size=args.map_size if protocol(remote) == "cas-store" else 0)
        result = _execute(handle, remote, files, args, intent=intent, local_handle=local_handle, close=close,
                          batch_result=batch_result)
        if lookup:
            return result if batch_result else operation.scalar_result(intent, result)
        ready = core.sync_driver_next(handle)
        require(ready["kind"] == "local_ready", "native local integration boundary", "invalid_state")
        if intent["action"] == "fetch" and intent["stream_sha256"] is None:
            # Native CLOSE+FINISH authorizes this local-only boundary. All
            # definition/tracking guards run before the first imported frame.
            from .remotes import canonical_target
            definition = local["definition"]
            backend = definition["backend"].encode("ascii")
            expected = backend, canonical_target(backend, definition["target"])
            guards = [(core.REF_TAG if row["kind"] == "tag" else core.REF_HEAD,
                       row["name"].encode("ascii"), checked_id(row["expected"], absent=True),
                       core.TRACKING_KEEP, None) for row in local["tracking_expected"]]
            updates = [(core.REF_TAG if row["kind"] == "tag" else core.REF_HEAD,
                        row["name"].encode("ascii"), checked_id(guard["expected"], absent=True),
                        core.TRACKING_PUT, checked_id(row["target"]))
                       for row, guard in zip(intent["updates"], local["tracking_expected"])]
            with repository(local["repository"], args.map_size, repo_handle=local_handle) as repo:
                native_manifest(core.sync_driver_event, handle, ready["sequence"], "attempt")
                tx = core.txn_begin(repo, core.TXN_WRITE)
                try:
                    core.txn_remote_apply_expected(tx, local["remote_name"].encode("ascii"), expected,
                                                   core.REMOTE_KEEP, None, guards)
                    core.txn_import_frames_file(tx, ready["path"])
                    core.txn_remote_apply_expected(tx, local["remote_name"].encode("ascii"), expected,
                                                   core.REMOTE_KEEP, None, updates)
                    core.txn_commit(tx)
                finally:
                    core.txn_abort(tx)
            result = result_for(intent["updates"])
        elif intent["action"] == "fetch":
            manifest = CanonicalManifest(files.path("manifests", intent["manifest_sha256"]), intent["manifest_sha256"])
            with TemporaryDirectory(prefix="dml-driver-import-", dir=state) as temporary:
                stream = Path(temporary) / "input.dmll"
                manifest.assemble(files, stream)
                batch = batch_result or len(intent["updates"]) != 1
                if batch and expected_remote is None:
                    from .remotes import canonical_target
                    backend = intent["target"]["backend"].encode("ascii")
                    expected_remote = backend, canonical_target(backend, {key: value for key, value in intent["target"].items() if key != "backend"})
                with repository(local["repository"], args.map_size, repo_handle=local_handle) as repo:
                    ready = core.sync_driver_next(handle)
                    native_manifest(core.sync_driver_event, handle, ready["sequence"], "attempt")
                    if batch:
                        core.repo_import_file_tracking_batch_remote_expected(repo, stream, Path(temporary) / "scratch",
                            local["remote_name"].encode("ascii"), intent["updates"], *expected_remote)
                    else:
                        row = intent["updates"][0]
                        tag = row["kind"] == "tag"
                        importer = (core.repo_import_file_tracking_tag if tag else core.repo_import_file_tracking)
                        extra = ()
                        if expected_remote is not None:
                            importer = (core.repo_import_file_tracking_tag_remote_expected if tag
                                        else core.repo_import_file_tracking_remote_expected)
                            extra = expected_remote
                        importer(repo, stream, Path(temporary) / "scratch", local["remote_name"].encode("ascii"),
                                 row["name"].encode("ascii"), None if row["expected"] is None else bytes.fromhex(row["expected"]), *extra)
            result = result_for(intent["updates"])
        else:
            _integrate_push(intent, args, local_handle)
        native_manifest(core.sync_driver_event, handle, ready["sequence"], "integrated")
        return result if batch_result else operation.scalar_result(intent, result)
    except BaseException as error:
        primary = error
        if handle is not None:
            _report_failure(handle, error)
        if not closed:
            closed = True
            clean = False
            try:
                context.__exit__(*sys.exc_info())
                clean = True
            except BaseException as cleanup_error:
                if getattr(cleanup_error, "status", None) == "outcome_unknown":
                    primary = cleanup_error
                    primary.operation_error = error
                else:
                    error.cleanup_error = cleanup_error
            finally:
                if handle is not None:
                    try:
                        action = core.sync_driver_next(handle)
                        if action["kind"] == "close":
                            _close_events(handle, action["sequence"], remote, clean)
                    except BaseException as cleanup_error:
                        primary.cleanup_error = cleanup_error
        if primary is not error:
            raise primary from error
        raise
    finally:
        if handle is not None:
            core.sync_driver_close(handle)
        if not closed:
            close()
