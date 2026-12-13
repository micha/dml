"""Test-only executable repository adapter backed by the real LocalEndpoint.

This thin wire bridge delegates all storage/publication authority to daggerml;
it is never installed. The opaque transport fixture remains independent.
"""
from pathlib import Path
import os
import sys

from daggerml import core
from daggerml._incremental_sync import LocalEndpoint, MAP_SIZE
from daggerml._sync_files import (COUNT_MAX, TOTAL_MAX, PIECE_MAX, MANIFEST_MAX,
                                 Files, SyncError, checked_digest, checked_id,
                                 checked_name, repository)
from remote_adapter_fixture import (PROTOCOL, BATCH_MAX, HEADS_JSON_MAX, encoded,
                                    read_message, rejected, reply, capability_fault)


def fields(request, *names):
    if request.keys() != {"op", *names}:
        raise SyncError("protocol_error", "native fixture fields")


def main():
    request = read_message()
    if (not isinstance(request, dict)
            or request.keys() != {"op", "protocol", "backend", "target", "runtime_options"}
            or request["op"] != "capabilities" or request["protocol"] != PROTOCOL
            or request["backend"] != "testnative"
            or not isinstance(request["target"], dict) or request["target"].keys() != {"directory"}
            or not isinstance(request["target"]["directory"], str)
            or not isinstance(request["runtime_options"], dict)):
        rejected("unsupported_profile")
        return 1
    directory = Path(request["target"]["directory"])
    directory.mkdir(parents=True, exist_ok=True)
    options = request["runtime_options"]
    map_size = options.get("map_size", MAP_SIZE)
    if type(map_size) is not int or map_size < (1 << 20):
        rejected("invalid_argument")
        return 1
    with repository(directory, map_size, create=True):
        pass
    remote = LocalEndpoint(directory, map_size, receipt_ttl_seconds=options.get("receipt_ttl_seconds", 0))

    def has(kind, digest, size):
        file = remote.scoped_files(kind).path(kind, digest)
        if size is not None and file.exists() and file.stat().st_size != size:
            # A valid object of another requested size is a negative probe;
            # independently preserve LocalEndpoint's corrupt-object rejection.
            remote.has(kind, digest, None)
            return False
        return remote.has(kind, digest, size)

    # Runtime options deliberately do not participate in endpoint identity.
    features = (["push_receipts"] if options.get("receipts", True) else []) + (["has_batch"] if options.get("batch", True) else [])
    if options.get("list_heads", True):
        features.append("list_heads")
    if options.get("head_delete", True):
        features.append("head_delete")
    if options.get("tag_delete", True):
        features.append("tag_delete")
    for feature in ("force_push", "receipt_expiry", "atomic_batch", "reachable_recovery"):
        if options.get(feature, True):
            features.append(feature)
    if options.get("allow_gc", False):
        features.append("native_gc")
    if options.get("allow_staging_cleanup", False):
        features.append("staging_admin")
    caps = {"protocol": PROTOCOL, "mode": "repository", "identity": remote.capabilities()["identity"],
            "limits": {"piece_max": PIECE_MAX, "manifest_max": MANIFEST_MAX,
                       "count_max": COUNT_MAX, "total_max": TOTAL_MAX, "batch_max": BATCH_MAX},
            "features": features}
    if options.get("typed_refs", True):
        caps["ref_kinds"] = options.get("ref_kinds", ["head", "tag"])
    capability_fault(caps, options.get("capability_fault"))
    trace = os.environ.get("DML_M4_ADAPTER_TRACE")
    def log(value):
        if trace:
            with open(trace, "ab") as output:
                output.write(encoded(value) + b"\n")
    log(request)
    reply(caps)
    maintenance_operation = None
    def record_maintenance_fault():
        marker = os.environ.get("DML_M4_MAINTENANCE_FAULT_TRACE")
        if marker and maintenance_operation:
            Path(marker).write_bytes(encoded({"backend": "testnative", "op": maintenance_operation, "fault": options.get("fault")}))
    while True:
        request = read_message()
        log(request)
        try:
            operation = request["op"]
            if operation == "close":
                fields(request)
                reply(None)
                if options.get("fault") == "close-nonzero":
                    record_maintenance_fault()
                    return 7
                return 0
            if operation in ("has", "put", "get"):
                fields(request, "kind", "digest", "size")
                kind, digest, size = request["kind"], request["digest"], request["size"]
                remote.scoped_files(kind).path(kind, digest)
                if size is not None and (type(size) is not int or not 0 < size <= Files.limit(kind)):
                    raise SyncError("invalid_bounds", "native fixture size")
                if operation == "has":
                    result = has(kind, digest, size)
                elif operation == "put":
                    remote.put(kind, digest, size, sys.stdin.buffer)
                    result = None
                else:
                    if not remote.has(kind, digest, size):
                        raise SyncError("not_found", "native fixture missing object")
                    reply({"size": remote.scoped_files(kind).path(kind, digest).stat().st_size})
                    remote.get(kind, digest, sys.stdout.buffer, size)
                    sys.stdout.buffer.flush()
                    continue
            elif operation == "has_batch":
                fields(request, "kind", "items")
                items = request["items"]
                if not isinstance(items, list) or not 0 < len(items) <= BATCH_MAX:
                    raise SyncError("invalid_bounds", "native fixture batch")
                for item in items:
                    if not isinstance(item, dict) or item.keys() != {"digest", "size"}:
                        raise SyncError("invalid_argument", "native fixture batch item")
                result = [has(request["kind"], item["digest"], item["size"]) for item in items]
            elif operation in ("tip", "tip_tag"):
                fields(request, "ref")
                if operation == "tip_tag" and "ref_kinds" not in caps:
                    raise SyncError("unsupported_profile", "native fixture typed refs")
                result = (remote.tip_tag if operation == "tip_tag" else remote.tip)(checked_name(request["ref"]))
            elif operation == "list_refs":
                fields(request)
                if "ref_kinds" not in caps:
                    raise SyncError("unsupported_profile", "native fixture typed refs")
                result = remote.list_refs()
                if len(encoded({"ok": result})) > HEADS_JSON_MAX:
                    raise SyncError("invalid_bounds", "native fixture typed list")
            elif operation == "list_heads":
                fields(request)
                result = remote.list_heads()
                if len(encoded({"ok": result})) > HEADS_JSON_MAX:
                    raise SyncError("invalid_bounds", "native fixture head list")
            elif operation in ("delete_head", "delete_tag"):
                fields(request, "ref", "expected")
                fault = options.get("fault")
                if fault == "crash-before-publish":
                    return 7
                result = getattr(remote, operation)(request["ref"], request["expected"])
                if fault == "crash-after-publish":
                    return 7
                if fault == "bad-publish-reply":
                    sys.stdout.buffer.write(b"invalid-json\n")
                    sys.stdout.buffer.flush()
                    return 7
            elif operation == "list_receipts":
                fields(request)
                result = remote.list_receipts()
                if len(encoded({"ok": result})) > HEADS_JSON_MAX:
                    raise SyncError("invalid_bounds", "native fixture receipt list")
            elif operation == "inspect_receipt":
                fields(request, "operation_id")
                result = remote.inspect_receipt(request["operation_id"])
            elif operation == "prune_receipt":
                fields(request, "operation_id", "token")
                result = remote.prune_receipt(request["operation_id"], request["token"])
            elif operation == "prune_receipts_older_than":
                fields(request, "cutoff")
                result = remote.prune_receipts_older_than(request["cutoff"])
            elif operation in ("select", "select_tag"):
                fields(request, "ref", "root")
                checked_id(request["root"])
                if operation == "select_tag" and "ref_kinds" not in caps:
                    raise SyncError("unsupported_profile", "native fixture typed refs")
                result = (remote.select_tag if operation == "select_tag" else remote.select)(checked_name(request["ref"]), request["root"])
            elif operation == "inventory":
                fields(request, "manifest_sha256")
                remote.inventory(checked_digest(request["manifest_sha256"]))
                result = None
            elif operation == "recover_select":
                fields(request, "ref_kind", "ref", "root", "stream_sha256", "manifest_sha256", "updates")
                if "reachable_recovery" not in features:
                    raise SyncError("unsupported_profile", "native fixture reachable recovery")
                result = remote.recover_select(request["ref_kind"], request["ref"], request["root"],
                    request["stream_sha256"], request["manifest_sha256"], updates=request["updates"])
            elif operation in ("gc_inspect", "gc_collect", "staging_inspect", "staging_cleanup"):
                fields(request, *(('expected', 'quiescent') if operation == "staging_cleanup" else ()))
                feature = "native_gc" if operation.startswith("gc_") else "staging_admin"
                if feature not in features:
                    raise SyncError("unsupported_profile", "native fixture maintenance privilege")
                mutates = operation in ("gc_collect", "staging_cleanup")
                if mutates:
                    maintenance_operation = operation
                fault = options.get("fault")
                if mutates and fault == "crash-before-publish":
                    record_maintenance_fault()
                    return 7
                result = (remote.staging_cleanup(request["expected"], request["quiescent"])
                          if operation == "staging_cleanup" else getattr(remote, operation)())
                if mutates and fault == "crash-after-publish":
                    record_maintenance_fault()
                    return 7
                if mutates and fault == "bad-publish-reply":
                    record_maintenance_fault()
                    sys.stdout.buffer.write(b"invalid-json\n")
                    sys.stdout.buffer.flush()
                    return 7
            elif operation == "select_batch":
                fields(request, "updates")
                if "atomic_batch" not in features:
                    raise SyncError("unsupported_profile", "native fixture atomic batch")
                result = remote.select_batch(request["updates"])
            elif operation in ("publish_batch", "lookup_batch"):
                fields(request, "intent")
                if "atomic_batch" not in features:
                    raise SyncError("unsupported_profile", "native fixture atomic batch")
                fault = options.get("fault")
                if operation == "publish_batch" and fault == "crash-before-publish":
                    return 7
                result = getattr(remote, operation)(request["intent"])
                if operation == "publish_batch" and fault == "crash-after-publish":
                    return 7
                if operation == "publish_batch" and fault == "bad-publish-reply":
                    sys.stdout.buffer.write(b"invalid-json\n")
                    sys.stdout.buffer.flush()
                    return 7
            elif operation in ("publish", "lookup"):
                fields(request, "intent")
                intent = request["intent"]
                row, = intent["updates"]
                if row["kind"] == "tag" and "ref_kinds" not in caps:
                    raise SyncError("unsupported_profile", "native fixture typed refs")
                fault = options.get("fault")
                if operation == "publish" and fault == "crash-before-publish":
                    return 7
                if operation == "publish":
                    # Recognize old exact receipts before checking today's head.
                    # This cheap wire-level stale guard does not replace the
                    # atomic native guard performed again by publish().
                    try:
                        result = remote.lookup(intent)
                    except core.Error as error:
                        if error.args[0] != "not_found":
                            raise
                        try:
                            current = (remote.tip_tag if row["kind"] == "tag" else remote.tip)(row["name"])
                        except core.Error as absent:
                            if absent.args[0] != "not_found":
                                raise
                            current = None
                        if current != row["expected"]:
                            raise SyncError("invalid_state", "native fixture stale guard")
                        result = remote.publish(intent)
                else:
                    result = remote.lookup(intent)
                if operation == "publish" and fault == "crash-after-publish":
                    return 7
            else:
                raise SyncError("protocol_error", "native fixture operation")
            reply(result)
        except core.Error as error:
            rejected(error.args[0])
        except SyncError as error:
            rejected(error.status)
        except FileNotFoundError:
            rejected("not_found")
        except (KeyError, TypeError, ValueError):
            rejected("invalid_argument")
        except OSError:
            rejected("storage_error")


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (EOFError, BrokenPipeError):
        raise SystemExit(1)
