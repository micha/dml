"""Test-only stdlib repository/CAS wire fixture, NOT a repository implementation.

Repository mode stores opaque already-selected DML snapshots. It exercises the
subprocess transport, not remote native ancestry/integrity guarantees. CAS mode
lets the real client's object-store policy/native scratch validation run.
"""
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import sys
import time
from tempfile import NamedTemporaryFile

PROTOCOL = "dml-remote-adapter-v1"
PIECE_MAX = (16 << 20) + 24
MANIFEST_MAX = 2 << 30
METADATA_MAX = 1 << 20
HEADS_JSON_MAX = 10 << 20
JSON_MAX = 4096
BATCH_MAX = 256
BLOCK = 64 << 10


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("ascii")


def reply(value, output=None):
    output = sys.stdout.buffer if output is None else output
    output.write(encoded({"ok": value}) + b"\n")
    output.flush()


def rejected(status):
    sys.stdout.buffer.write(encoded({"error": status}) + b"\n")
    sys.stdout.buffer.flush()


def read_message():
    line = sys.stdin.buffer.readline((1 << 20) + 2)
    if not line:
        raise EOFError()
    if not line.endswith(b"\n") or len(line) > (1 << 20) + 1:
        raise ValueError("oversized fixture frame")
    request = json.loads(line)
    bound = ((1 << 20) if request.get("op") == "prune_receipt" else
             (256 << 10) if request.get("op") in ("select_batch", "publish_batch", "lookup_batch", "publish", "lookup", "recover_select") else
             (64 << 10) if request.get("op") in ("has_batch", "head_batch") else JSON_MAX)
    if len(line) > bound + 1 or encoded(request) + b"\n" != line:
        raise ValueError("noncanonical fixture frame")
    return request


def copy_bytes(source, output, size, digest=None):
    while size:
        data = source.read(min(size, BLOCK))
        if not data:
            raise EOFError()
        if output is not None:
            output.write(data)
        if digest is not None:
            digest.update(data)
        size -= len(data)


def atomic_json(path, value):
    with NamedTemporaryFile(dir=path.parent, delete=False) as out:
        tmp = Path(out.name)
        out.write(encoded(value))
    os.replace(tmp, path)


def drift_metadata(path):
    # Test-only valid metadata mutation: a canonical encoding cannot change
    # bytes without changing a value. Toggle an allowed TTL policy far beyond
    # every fixture epoch so no receipt expires within these test bounds.
    value = json.loads(path.read_bytes())
    value["receipt_ttl_seconds"] = ((1 << 64) - 2 if value.get("receipt_ttl_seconds") == (1 << 64) - 1
                                    else (1 << 64) - 1)
    path.write_bytes(encoded(value))


def capability_fault(caps, fault):
    """Deliberately malformed declarations for strict negotiation controls."""
    if fault == "unknown-feature":
        caps["features"].append("unknown")
    elif fault == "mixed-mode":
        caps["checksum" if caps["mode"] == "repository" else "ref_kinds"] = (
            "sha256" if caps["mode"] == "repository" else ["head", "tag"])
    elif fault == "small-batch":
        caps["limits"]["batch_max"] = 255
    elif fault == "partial-gc":
        caps["features"].remove("delete_object")
    return caps


def main():
    request = read_message()
    if (not isinstance(request, dict)
            or request.keys() != {"op", "protocol", "backend", "target", "runtime_options"}
            or request["op"] != "capabilities" or request["protocol"] != PROTOCOL
            or request["backend"] not in ("testrepo", "testcas")
            or not isinstance(request["target"], dict) or request["target"].keys() != {"directory"}
            or not isinstance(request["target"]["directory"], str)
            or not isinstance(request["runtime_options"], dict)):
        rejected("unsupported_profile")
        return 1
    backend = request["backend"]
    mode = "cas-store" if backend == "testcas" else "repository"
    options = request["runtime_options"]
    fault = options.get("fault", "none")
    directory = Path(request["target"]["directory"])
    directory.mkdir(parents=True, exist_ok=True)
    trace = directory / "trace.jsonl"
    state_path = directory / "state.json"
    state = json.loads(state_path.read_bytes()) if state_path.exists() else {"heads": {}, "tags": {}, "receipts": {}}

    def log(req):
        with trace.open("ab") as out:
            out.write(encoded({"pid": os.getpid(), **req}) + b"\n")
    log(request)

    def path(key):
        if not isinstance(key, str) or any(part in ("", ".", "..") for part in key.split("/")):
            raise ValueError("bad fixture object key")
        return directory / "objects" / key

    def metadata():
        file = path("metadata.json")
        return ('"' + sha256(file.read_bytes()).hexdigest() + '"', file) if file.exists() else (None, file)

    def head(key):
        file = path(key)
        if not file.exists():
            return {"exists": False}
        digest = sha256(file.read_bytes()).hexdigest()
        return {"exists": True, "size": file.stat().st_size,
                "sha256": "0" * 64 if fault == "lying-head" else digest}

    identity = sha256(encoded({"backend": backend, **request["target"],
                              **({"options": options} if fault == "runtime-identity" else {})})).hexdigest()
    features = (["head_batch", "get_range", "list_page", "delete_object"] if mode == "cas-store" else
                ["has_batch", "list_heads", "push_receipts", "atomic_batch", "head_delete"])
    if options.get("gc") is False:
        features = [feature for feature in features if feature not in ("list_page", "delete_object")]
    if options.get("get_range") is False:
        features = [feature for feature in features if feature != "get_range"]
    if options.get("batch") is False:
        features = [feature for feature in features if not feature.endswith("batch")]
    if options.get("list_heads") is False:
        features = [feature for feature in features if feature != "list_heads"]
    if options.get("receipts") is False:
        features = [feature for feature in features if feature != "push_receipts"]
    if options.get("head_delete") is False:
        features = [feature for feature in features if feature != "head_delete"]
    limits = ({"object_max": MANIFEST_MAX, "metadata_max": METADATA_MAX, "batch_max": BATCH_MAX}
              if mode == "cas-store" else {"piece_max": PIECE_MAX, "manifest_max": MANIFEST_MAX,
                "count_max": 16777216, "total_max": 1 << 40, "batch_max": BATCH_MAX})
    caps = {"protocol": PROTOCOL, "mode": mode, "identity": identity, "limits": limits, "features": features}
    if mode == "cas-store":
        caps["checksum"] = "sha256"
    elif options.get("typed_refs", True):
        caps["ref_kinds"] = options.get("ref_kinds", ["head", "tag"])
    capability_fault(caps, options.get("capability_fault"))
    if fault == "timeout":
        time.sleep(30)
        return 7
    if fault == "oversized":
        sys.stdout.buffer.write(b'{"ok":"' + b'x' * 5000 + b'"}\n')
        sys.stdout.buffer.flush()
        return 0
    if fault == "duplicate":
        sys.stdout.buffer.write(b'{"ok":null,"ok":' + encoded(caps) + b'}\n')
        sys.stdout.buffer.flush()
        return 0
    if fault == "badcap":
        caps["limits"]["batch_max"] = 257
    elif fault == "noise":
        sys.stdout.buffer.write(b"unexpected banner\n")
        sys.stdout.buffer.flush()
        return 0
    elif fault == "crash-before":
        return 7
    if fault == "noncanonical":
        sys.stdout.buffer.write(json.dumps({"ok": caps}, sort_keys=True).encode("ascii") + b"\n")
        sys.stdout.buffer.flush()
    else:
        reply(caps)

    deleted_count = 0
    terminal_listed = False
    while True:
        request = read_message()
        log(request)
        op = request["op"]
        # Reject invalid names before any filesystem access or payload transfer.
        # Errors stay framed so a conforming client can still close the session.
        try:
            if mode == "cas-store":
                if op in ("head", "get", "put_immutable"):
                    path(request["key"])
                elif op == "head_batch":
                    keys = request["keys"]
                    if not isinstance(keys, list) or not 0 < len(keys) <= BATCH_MAX:
                        rejected("invalid_bounds")
                        continue
                    for key in keys:
                        path(key)
            elif op in ("has", "get", "put", "has_batch"):
                if request["kind"] not in ("pieces", "manifests"):
                    raise ValueError("bad fixture object kind")
                digests = [row["digest"] for row in request["items"]] if op == "has_batch" else [request["digest"]]
                if any(not isinstance(digest, str) or len(digest) != 64
                       or any(char not in "0123456789abcdef" for char in digest) for digest in digests):
                    raise ValueError("bad fixture digest")
        except (KeyError, TypeError, ValueError):
            rejected("invalid_argument")
            continue
        if op == "close":
            if fault == "close-eof":
                return 0
            if fault == "close-error":
                rejected("storage_error")
                return 0
            reply(None)
            if fault == "close-noise":
                sys.stdout.buffer.write(b"noise")
                sys.stdout.buffer.flush()
            return 7 if fault in ("close-nonzero", "publish-rejected-close-nonzero", "conflict-close-nonzero") else 0
        if mode == "cas-store":
            if op == "list_page":
                if "list_page" not in features:
                    rejected("unsupported_profile")
                    continue
                cursor, limit = request.get("continuation"), request.get("limit")
                if (request.keys() != {"op", "continuation", "limit"}
                        or type(limit) is not int or not 1 <= limit <= 128
                        or (cursor is not None and (not isinstance(cursor, str) or not cursor.isascii() or not cursor.isdecimal()))):
                    rejected("invalid_argument")
                    continue
                objects = directory / "objects"
                rows = sorted(({"key": file.relative_to(objects).as_posix(), "size": file.stat().st_size}
                               for file in objects.rglob("*") if file.is_file()), key=lambda row: row["key"].encode("utf-8"))
                if fault == "gc-list-escaping":
                    rows.insert(0, {"key": "../foreign", "size": 1})
                start = int(cursor) if cursor is not None else 0
                page = rows[start:start + limit]
                next_cursor = str(start + limit) if start + limit < len(rows) else None
                if fault == "gc-list-duplicate" and page:
                    page = [page[0], page[0]]
                elif fault == "gc-list-reversed":
                    page.reverse()
                elif fault == "gc-list-empty-truncated":
                    page, next_cursor = [], "again"
                elif fault == "gc-list-repeated-cursor":
                    next_cursor = cursor or "1"
                elif fault == "gc-list-cross-page-duplicate" and rows:
                    page, next_cursor = rows[:1], "1" if cursor is None else None
                elif fault == "gc-list-bad-size" and page:
                    page[0]["size"] = True
                reply({"objects": page, "continuation": next_cursor})
                if next_cursor is None and not terminal_listed:
                    terminal_listed = True
                    file = path("metadata.json")
                    if fault == "gc-etag-drift" and file.exists():
                        drift_metadata(file)
                    elif fault == "gc-metadata-disappear":
                        file.unlink(missing_ok=True)
            elif op == "delete_object":
                key = request.get("key")
                if "delete_object" not in features:
                    rejected("unsupported_profile")
                    continue
                if (request.keys() != {"op", "key"} or not isinstance(key, str)
                        or key.count("/") != 1 or key.split("/")[0] not in ("pieces", "manifests")
                        or len(key.split("/")[1]) != 64
                        or any(char not in "0123456789abcdef" for char in key.split("/")[1])):
                    rejected("invalid_argument")
                    continue
                if fault == "gc-delete-denied" or (fault == "gc-delete-partial" and deleted_count == 1):
                    rejected("write_rejected")
                    continue
                path(key).unlink(missing_ok=True)
                deleted_count += 1
                if fault == "gc-delete-drift" and deleted_count == 1:
                    drift_metadata(path("metadata.json"))
                if fault == "gc-delete-unknown" and deleted_count == 2:
                    return 7
                reply(None)
            elif op == "head":
                reply(head(request["key"]))
            elif op == "head_batch":
                keys = request["keys"]
                if not 0 < len(keys) <= BATCH_MAX:
                    rejected("invalid_bounds")
                    continue
                result = [head(key) for key in keys]
                if fault == "reversed-batch":
                    result.reverse()
                reply(result[:-1] if fault == "short-batch" else result)
            elif op in ("get", "get_metadata"):
                is_metadata = op == "get_metadata"
                ranged = "range" in request
                if request.keys() != ({"op"} if is_metadata else {"op", "key"} | ({"range"} if ranged else set())):
                    rejected("protocol_error")
                    continue
                if ranged:
                    if "get_range" not in features:
                        rejected("unsupported_profile")
                        continue
                    bounds = request["range"]
                    if (not isinstance(bounds, list) or len(bounds) != 2
                            or any(type(value) is not int or not 0 <= value < (1 << 64) for value in bounds)
                            or bounds[0] > bounds[1] or bounds[1] - bounds[0] >= MANIFEST_MAX):
                        rejected("invalid_bounds")
                        continue
                file = path("metadata.json" if is_metadata else request["key"])
                if not file.exists():
                    if is_metadata:
                        reply({"exists": False})
                    else:
                        rejected("not_found")
                    continue
                data = file.read_bytes()
                if ranged:
                    start, end = bounds
                    if end >= len(data):
                        rejected("invalid_bounds")
                        continue
                    if fault != "range-ignored":
                        data = data[start:end + 1]
                    if fault == "range-shift":
                        data = bytes(value ^ 1 for value in data)
                header = ({"exists": True, "etag": metadata()[0], "size": len(data)} if is_metadata else
                          {"size": len(data), "sha256": "0" * 64 if fault == "lying-get" or (ranged and fault == "range-sha") else sha256(data).hexdigest()})
                if ranged and fault in ("range-zero", "range-oversized"):
                    header["size"] = 0 if fault == "range-zero" else MANIFEST_MAX + 1
                reply(header)
                truncated = fault == "truncate" or (ranged and fault == "range-truncate")
                sys.stdout.buffer.write(data[:-1] if truncated else data)
                if ranged and fault == "range-extra":
                    sys.stdout.buffer.write(b"x")
                sys.stdout.buffer.flush()
                if truncated:
                    return 0
            elif op in ("put_immutable", "cas_metadata"):
                is_metadata = op == "cas_metadata"
                key = "metadata.json" if is_metadata else request["key"]
                file = path(key)
                file.parent.mkdir(parents=True, exist_ok=True)
                temporary = None
                try:
                    with NamedTemporaryFile(dir=file.parent, delete=False) as out:
                        temporary = Path(out.name)
                        digest = sha256()
                        copy_bytes(sys.stdin.buffer, out, request["size"], digest)
                except BaseException:
                    if temporary is not None:
                        temporary.unlink(missing_ok=True)
                    raise
                if not is_metadata and digest.hexdigest() != request["sha256"]:
                    temporary.unlink()
                    rejected("integrity_error")
                    continue
                if is_metadata and fault == "crash-before-publish":
                    temporary.unlink()
                    return 7
                if is_metadata and fault in ("write-rejected", "publish-rejected-close-nonzero"):
                    temporary.unlink()
                    rejected("write_rejected")
                    continue
                if is_metadata and fault in ("cas-concurrent-receipt", "cas-concurrent-head",
                                               "cas-concurrent-delete-head", "cas-concurrent-tag",
                                               "cas-concurrent-delete-tag", "cas-concurrent-prune"):
                    concurrent = json.loads(file.read_bytes())
                    if fault == "cas-concurrent-receipt":
                        receipt = json.loads(encoded(next(iter(concurrent["receipts"].values()))))
                        receipt["intent"]["operation_id"] = "concurrent"
                        concurrent["receipts"]["concurrent"] = receipt
                    elif fault == "cas-concurrent-head":
                        concurrent["heads"]["review"]["root"] = "2" * 32
                    elif fault == "cas-concurrent-delete-head":
                        del concurrent["heads"]["review"]
                    elif fault == "cas-concurrent-tag":
                        concurrent["tags"]["review"]["root"] = "2" * 32
                    elif fault == "cas-concurrent-delete-tag":
                        del concurrent["tags"]["review"]
                    else:
                        del concurrent["receipts"]["first"]
                    file.write_bytes(encoded(concurrent))
                accepted = metadata()[0] == request["expected_etag"] if is_metadata else not file.exists()
                if (is_metadata and fault == "broken-cas") or (not is_metadata and fault == "immutable-overwrite"):
                    accepted = True
                if is_metadata and fault in ("cas-conflict", "conflict-close-nonzero"):
                    accepted = False
                head_deletion = False
                if is_metadata and fault in ("delete-head-drop-receipts", "delete-head-lost-reply") and file.exists():
                    candidate = json.loads(temporary.read_bytes())
                    previous = json.loads(file.read_bytes())
                    head_deletion = bool(previous.get("heads", {}).keys() - candidate.get("heads", {}).keys())
                    if head_deletion and fault == "delete-head-drop-receipts":
                        candidate["receipts"] = {}
                        temporary.write_bytes(encoded(candidate))
                if accepted:
                    os.replace(temporary, file)
                else:
                    temporary.unlink()
                if head_deletion and fault == "delete-head-lost-reply":
                    return 7
                if is_metadata and fault in ("crash-after-publish", "bad-publish-reply"):
                    if fault == "bad-publish-reply":
                        sys.stdout.buffer.write(b"invalid-json\n")
                        sys.stdout.buffer.flush()
                    return 7
                if is_metadata and fault in ("publish-transport-error", "publish-protocol-error"):
                    rejected("transport_error" if fault == "publish-transport-error" else "protocol_error")
                    continue
                reply({"published" if is_metadata else "created": accepted})
            else:
                rejected("protocol_error")
        else:
            if op in ("has", "get", "put"):
                kind, digest = request["kind"], request["digest"]
                file = path(f"{kind}/{digest}")
                size = request.get("size")
                if op == "has":
                    reply(file.exists() and sha256(file.read_bytes()).hexdigest() == digest
                          and (size is None or file.stat().st_size == size))
                elif op == "put":
                    file.parent.mkdir(parents=True, exist_ok=True)
                    temporary = None
                    try:
                        with NamedTemporaryFile(dir=file.parent, delete=False) as out:
                            temporary = Path(out.name)
                            actual = sha256()
                            copy_bytes(sys.stdin.buffer, out, size, actual)
                        if actual.hexdigest() != digest:
                            rejected("integrity_error")
                        elif file.exists():
                            if file.read_bytes() != temporary.read_bytes():
                                rejected("integrity_error")
                            else:
                                reply(None)
                        else:
                            os.link(temporary, file)
                            reply(None)
                    finally:
                        if temporary is not None:
                            temporary.unlink(missing_ok=True)
                else:
                    if not file.exists():
                        rejected("not_found")
                        continue
                    reply({"size": file.stat().st_size})
                    data = file.read_bytes()
                    if fault == "lying-get":
                        data = bytes([data[0] ^ 1]) + data[1:]
                    sys.stdout.buffer.write(data[:-1] if fault == "truncate" else data)
                    sys.stdout.buffer.flush()
                    if fault == "truncate":
                        return 0
            elif op == "has_batch":
                items = request["items"]
                if not 0 < len(items) <= BATCH_MAX:
                    rejected("invalid_bounds")
                    continue
                result = []
                for row in items:
                    file = path(f'{request["kind"]}/{row["digest"]}')
                    result.append(file.exists() and sha256(file.read_bytes()).hexdigest() == row["digest"]
                                  and (row["size"] is None or file.stat().st_size == row["size"]))
                reply(result[:-1] if fault == "short-batch" else result)
            elif op == "inventory":
                reply(None)
            elif op in ("tip", "tip_tag"):
                pointer = state["tags" if op == "tip_tag" else "heads"].get(request["ref"])
                reply(pointer["root"]) if pointer is not None else rejected("not_found")
            elif op == "list_refs":
                reply({group: {name: pointer["root"] for name, pointer in state[group].items()}
                       for group in ("heads", "tags")})
            elif op == "list_heads":
                result = {name: pointer["root"] for name, pointer in state["heads"].items()}
                if fault == "list-heads-over-limit":
                    # A valid canonical head map, but deliberately bypass the
                    # server's bound. A client with a relaxed bound would accept.
                    reply(result)
                elif len(encoded({"ok": result})) > HEADS_JSON_MAX:
                    rejected("invalid_bounds")
                else:
                    reply(result)
            elif op == "delete_head":
                if request.keys() != {"op", "ref", "expected"} or not isinstance(request["ref"], str) or re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}", request["ref"]) is None or not isinstance(request["expected"], str) or re.fullmatch(r"[0-9a-f]{32}", request["expected"]) is None:
                    rejected("invalid_argument")
                    continue
                if fault == "crash-before-publish":
                    return 7
                pointer = state["heads"].get(request["ref"])
                if pointer is None:
                    rejected("not_found")
                elif pointer["root"] != request["expected"]:
                    rejected("invalid_state")
                else:
                    del state["heads"][request["ref"]]
                    atomic_json(state_path, state)
                    if fault in ("crash-after-publish", "bad-publish-reply"):
                        if fault == "bad-publish-reply":
                            sys.stdout.buffer.write(b"invalid-json\n")
                            sys.stdout.buffer.flush()
                        return 7
                    reply(None)
            elif op in ("list_receipts", "inspect_receipt", "prune_receipt"):
                def inspection(name, receipt):
                    # Independent fixture projection, not the production codec.
                    from fixture_streams import receipt_descriptors, push_receipt
                    intent = receipt["intent"]
                    updates = intent["updates"]
                    return {"profile": "dml-push-receipt-v1", "operation_id": name,
                            "token": push_receipt(updates, intent["stream_sha256"], receipt["created_at"]).hex(),
                            "created_at": receipt["created_at"],
                            "updates": updates, "roots": intent["roots"],
                            "updates_sha256": sha256(receipt_descriptors(updates)).hexdigest(),
                            "stream_sha256": intent["stream_sha256"]}
                if op == "list_receipts":
                    reply([inspection(name, intent) for name, intent in sorted(state["receipts"].items())])
                else:
                    name = request["operation_id"]
                    intent = state["receipts"].get(name)
                    if intent is None:
                        rejected("not_found")
                    elif op == "inspect_receipt":
                        reply(inspection(name, intent))
                    elif request["token"] != inspection(name, intent)["token"]:
                        rejected("invalid_state")
                    else:
                        if fault == "crash-before-publish":
                            return 7
                        del state["receipts"][name]
                        atomic_json(state_path, state)
                        if fault == "crash-after-publish":
                            return 7
                        reply(None)
            elif op in ("select", "select_tag"):
                pointer = state["tags" if op == "select_tag" else "heads"].get(request["ref"])
                if pointer is None:
                    rejected("not_found")
                elif pointer["root"] != request["root"]:
                    rejected("invalid_state")
                else:
                    reply({key: pointer[key] for key in ("root", "manifest_sha256", "stream_sha256")})
            elif op == "select_batch":
                pointers = {}
                for row in request["updates"]:
                    pointer = state["tags" if row["kind"] == "tag" else "heads"].get(row["name"])
                    if pointer is None or pointer["root"] != row["target"]:
                        rejected("not_found" if pointer is None else "invalid_state")
                        break
                    pointers[row["kind"], row["target"]] = pointer
                else:
                    roots = sorted({key[1] for key in pointers})
                    # The fixture keeps opaque native snapshots. A single root
                    # already has a complete union; multi-root unions must have
                    # been published together in a previous receipt.
                    selected = next((r["intent"] for r in state["receipts"].values() if r["intent"]["roots"] == roots), None)
                    if len(roots) == 1:
                        selected = next(iter(pointers.values()))
                    if selected is None:
                        rejected("unsupported_profile")
                    else:
                        reply({"roots": roots, "pointers": [pointers[key] for key in sorted(pointers)],
                               **{key: selected[key] for key in ("manifest_sha256", "stream_sha256")}})
            elif op in ("publish", "lookup", "publish_batch", "lookup_batch"):
                intent = request["intent"]
                if intent.get("profile") != "dml-sync-operation-v1" or intent.get("version") != 1:
                    rejected("invalid_argument")
                    continue
                result = {namespace: {row["name"]: row["target"] for row in intent["updates"]
                                      if row["kind"] == kind and row["op"] != "delete"}
                          for namespace, kind in (("heads", "head"), ("tags", "tag"))}
                if op in ("publish", "lookup"):
                    row, = intent["updates"]
                    result = row["target"]
                old_receipt = state["receipts"].get(intent["operation_id"])
                projected = {**intent, "local": None}
                if old_receipt is not None:
                    reply(result) if old_receipt["intent"] == projected else rejected("invalid_state")
                elif op in ("lookup", "lookup_batch"):
                    rejected("not_found")
                else:
                    if fault == "crash-before-publish":
                        return 7
                    if fault in ("write-rejected", "publish-rejected-close-nonzero"):
                        rejected("write_rejected")
                        continue
                    valid = True
                    for row in intent["updates"]:
                        old = state["tags" if row["kind"] == "tag" else "heads"].get(row["name"])
                        if (old["root"] if old else None) != row["expected"]:
                            valid = False
                    if not valid:
                        rejected("invalid_state")
                        continue
                    for row in intent["updates"]:
                        refs = state["tags" if row["kind"] == "tag" else "heads"]
                        if row["op"] == "delete":
                            refs.pop(row["name"], None)
                        else:
                            refs[row["name"]] = next(p for p in intent["pointers"] if
                                (p["ref_kind"], p["root"]) == (row["kind"], row["target"]))
                    state["receipts"][intent["operation_id"]] = {"intent": projected, "created_at": int(time.time())}
                    atomic_json(state_path, state)
                    if fault in ("crash-after-publish", "bad-publish-reply"):
                        if fault == "bad-publish-reply":
                            sys.stdout.buffer.write(b"invalid-json\n")
                            sys.stdout.buffer.flush()
                        return 7
                    if fault in ("publish-transport-error", "publish-protocol-error"):
                        rejected("transport_error" if fault == "publish-transport-error" else "protocol_error")
                        continue
                    reply(result)
            else:
                rejected("protocol_error")


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (EOFError, BrokenPipeError):
        sys.exit(1)
