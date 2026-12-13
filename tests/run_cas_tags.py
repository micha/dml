"""Observe real shared CAS tag publication, typed metadata and full-closure GC.

The disk store implements only conditional immutable IO; installed native code
and ObjectStoreEndpoint run unchanged. This is not AWS/SDK/concurrent-server
coverage. Quint, not the observer, chooses success and rejection verdicts.
"""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from daggerml import core, _incremental_sync as app
from daggerml._incremental_files import Manifest, capture
from daggerml._object_store import ObjectStoreEndpoint
from daggerml._sync_files import Files, SyncError, encoded, repository
from fixture_streams import HEADER
from check_remote_adapter import seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


class DiskStore:
    gc_supported = True
    batch_max = 3
    identity = "a" * 64

    def __init__(self, directory):
        self.directory = directory
        directory.mkdir()
        self.revision = 0
        self.events = []

    def path(self, key):
        return self.directory / key

    def get_metadata(self):
        self.events.append("read")
        path = self.path("metadata.json")
        return (f'"revision-{self.revision}"', path.read_bytes()) if path.exists() else (None, None)

    def replace_metadata(self, state):
        self.path("metadata.json").write_bytes(encoded(state))
        self.revision += 1

    def cas_metadata(self, expected, data):
        self.events.append("cas")
        etag, _ = self.get_metadata()
        if etag != expected:
            return False
        self.path("metadata.json").write_bytes(data)
        self.revision += 1
        return True

    def head(self, key):
        path = self.path(key)
        return {"size": path.stat().st_size, "sha256": sha256(path.read_bytes()).hexdigest()} if path.exists() else None

    def head_batch(self, keys):
        assert 0 < len(keys) <= self.batch_max
        self.events.append("head_batch")
        rows = []
        for key in keys:
            path = self.path(key)
            rows.append({"size": path.stat().st_size, "sha256": sha256(path.read_bytes()).hexdigest()}
                        if path.exists() else None)
        return rows

    def get(self, key, stream, limit):
        data = self.path(key).read_bytes()
        assert len(data) <= limit
        stream.write(data)
        return {"size": len(data), "sha256": sha256(data).hexdigest()}

    def put_immutable(self, key, size, digest, stream):
        self.events.append("put")
        data = stream.read(size + 1)
        assert len(data) == size and sha256(data).hexdigest() == digest
        path = self.path(key)
        path.parent.mkdir(exist_ok=True)
        try:
            with path.open("xb") as output:
                output.write(data)
        except FileExistsError:
            pass

    def list_page(self, continuation, limit):
        self.events.append("list")
        rows = sorted(({"key": path.relative_to(self.directory).as_posix(), "size": path.stat().st_size}
                       for path in self.directory.rglob("*") if path.is_file()), key=lambda row: row["key"])
        start = int(continuation or 0)
        return {"objects": rows[start:start + limit],
                "continuation": str(start + limit) if start + limit < len(rows) else None}

    def delete_object(self, key):
        self.events.append("delete")
        self.path(key).unlink(missing_ok=True)


from operation_fixtures import scalar, selection, receipt as cas_receipt, alter_scalar


def workflow(work):
    source = work / "source"
    ids, records, _ = seed(source)
    source_before = (source / "data.mdb").read_bytes()
    store = DiskStore(work / "objects")
    target = {"backend": "testcas", "directory": str(store.directory)}
    rows = []
    aliases = {value.hex(): name for name, value in ids.items()}
    files = Files(work / "capture")
    manifests = {}

    def endpoint():
        return ObjectStoreEndpoint(store, target, app.MAP_SIZE, files)

    def state():
        path = store.path("metadata.json")
        return json.loads(path.read_bytes()) if path.exists() else {"heads": {}, "tags": {}, "receipts": {}}

    def intent(label, kind, operation, ref="review", expected=None):
        manifest = capture(source, ids[label], files, app.MAP_SIZE, ref_kind=kind)
        manifests[operation] = manifest
        return scalar("push", target, kind, ref, ids[expected].hex() if expected else None,
                      selection(manifest), operation_id=operation)

    def publish(value, receiver=None):
        receiver = receiver or endpoint()
        receiver.preflight(value)
        app._copy_push(receiver, files, Manifest(files.path("manifests", value["manifest_sha256"])), None)
        return receiver.publish(value)

    def immutable():
        return {path.relative_to(store.directory).as_posix(): sha256(path.read_bytes()).hexdigest()
                for path in store.directory.rglob("*") if path.is_file() and path.name != "metadata.json"}

    def observe(label, call):
        before, previous = state(), immutable()
        raw = store.path("metadata.json").read_bytes() if store.path("metadata.json").exists() else None
        start = len(store.events)
        status, value = "ok", None
        try:
            value = call()
        except (core.Error, SyncError) as error:
            status = error.status if isinstance(error, SyncError) else error.args[0]
        after, current = state(), immutable()
        now = store.path("metadata.json").read_bytes() if store.path("metadata.json").exists() else None
        events = store.events[start:]
        def refs(snapshot, key):
            return [name + ":" + aliases.get(pointer["root"], pointer["root"])
                    for name, pointer in sorted(snapshot.get(key, {}).items())]
        rows.append({"label": label, "status": status,
                     "headsPreserved": before.get("heads") == after.get("heads"),
                     "tagsPreserved": before.get("tags") == after.get("tags"),
                     "receiptsPreserved": before.get("receipts") == after.get("receipts"),
                     "metadataPreserved": raw == now,
                     "immutablePreserved": previous == current,
                     "oldBytesPreserved": all(current.get(key) == digest for key, digest in previous.items()),
                     "sourcePreserved": source_before == (source / "data.mdb").read_bytes(),
                     "heads": refs(after, "heads"), "tags": refs(after, "tags"),
                     "receipts": sorted(after.get("receipts", {})),
                     "puts": events.count("put"), "cas": events.count("cas"), "deletes": events.count("delete"),
                     "resultKind": value["updates"][0]["kind"] if isinstance(value, dict) and "updates" in value else "",
                     "reportTags": value.get("tags", -1) if isinstance(value, dict) else -1,
                     **{key: value.get(key, -1) if isinstance(value, dict) else -1
                        for key in ("nativeHeads", "nativeTags", "nativeMatches", "nativeRecords")},
                     "nativeTracking": value.get("nativeTracking", "") if isinstance(value, dict) else ""})
        return value

    old = {"profile": "dml-cas-typed-refs-v1", "inventory_scope": "typed-sha256", "version": 2,
           "heads": {}, "tags": {}, "receipts": {}}
    store.replace_metadata(old)
    observe("old-layout", lambda: endpoint().capabilities())
    store.path("metadata.json").unlink()
    head = intent("base", "head", "head")
    tag = intent("tag-merge", "tag", "tag")
    duplicate = intent("tag-merge", "tag", "duplicate")
    historical = intent("divergent", "tag", "historical", ref="historical")
    observe("head-create", lambda: publish(head))
    observe("tag-create", lambda: publish(tag))
    observe("same-tip-tag", lambda: publish(duplicate))
    observe("nonabsent-tag", lambda: endpoint().publish(alter_scalar(duplicate, expected=ids["tag-merge"].hex())))
    observe("kind-collision", lambda: endpoint().lookup({**tag, "operation_id": "head"}))
    receipt = observe("typed-inspection", lambda: endpoint().inspect_receipt("tag"))
    observe("tag-receipt-prune", lambda: endpoint().prune_receipt("tag", receipt["token"]))

    # A missing live tag-only piece cannot be repaired from the warm local cache.
    tag_manifest = manifests["tag"]
    head_rows = set(manifests["head"].rows())
    digest, _ = next(row for row in reversed(list(tag_manifest.rows())) if row not in head_rows)
    damaged = store.path("pieces/" + digest)
    original = damaged.read_bytes()
    damaged.unlink()
    fresh = intent("side", "head", "fresh", ref="fresh")
    observe("missing-tag-preflight", lambda: publish(fresh))
    observe("missing-tag-gc", lambda: endpoint().gc_inspect())
    damaged.write_bytes(original)
    inspect = observe("tag-only-gc-inspect", lambda: endpoint().gc_inspect())
    observe("tag-only-gc-collect", lambda: endpoint().gc_collect(inspect["token"], True))

    # Complete native readback after the tag receipt is gone and explicit GC ran.
    def readback():
        pointer = endpoint().select_tag("review", ids["tag-merge"].hex())
        manifest = Manifest(store.path("manifests/" + pointer["manifest_sha256"]))
        manifest.check_intent({**pointer, "ref_kind": "tag"})
        incoming = Files(work / "readback-files")
        for digest, size in manifest.rows():
            with store.path("pieces/" + digest).open("rb") as source_file:
                incoming.put("pieces", digest, size, source_file)
        stream = work / "readback.dmll"
        manifest.assemble(incoming, stream)
        with repository(work / "readback", app.MAP_SIZE, create=True) as handle:
            core.repo_import_file_tracking_tag(handle, stream, work / "readback-index", b"origin", b"review", None)
            txn = core.txn_begin(handle, core.TXN_READ)
            try:
                result = {"nativeHeads": len(core.txn_ref_list(txn)), "nativeTags": len(core.txn_tag_list(txn)),
                          "nativeTracking": aliases.get(core.txn_tracking_tag_get(txn, b"origin", b"review").hex(), "unknown"),
                          "nativeMatches": 0, "nativeRecords": 0}
                for (kind, identifier), (packed, label) in records.items():
                    if label in ("base", "side", "tag-parent", "tag-merge"):
                        actual = (core.txn_get_datum(txn, identifier) if kind == core.REC_DATUM
                                  else core.txn_get_object(txn, kind, identifier))
                        result["nativeMatches"] += actual == packed
                        result["nativeRecords"] += 1
                return result
            finally:
                core.txn_abort(txn)
    observe("all-parent-native-readback", readback)
    observe("historical-tag-create", lambda: publish(historical))
    saved = state()
    del saved["tags"]["historical"]  # Fixture-owned release, NOT a tag-delete API.
    store.replace_metadata(saved)
    historical_manifest = manifests["historical"]
    only_piece = store.path("pieces/" + next(historical_manifest.rows())[0])
    original = only_piece.read_bytes()
    only_piece.unlink()
    observe("receipt-only-missing-preflight", lambda: publish(fresh))
    observe("receipt-only-missing-gc", lambda: endpoint().gc_inspect())
    only_piece.write_bytes(original)
    inspect = observe("receipt-only-gc-inspect", lambda: endpoint().gc_inspect())
    observe("receipt-only-gc-collect", lambda: endpoint().gc_collect(inspect["token"], True))
    observe("typed-historical-recovery", lambda: endpoint().lookup(historical))
    record = endpoint().inspect_receipt("historical")
    observe("historical-prune", lambda: endpoint().prune_receipt("historical", record["token"]))
    inspect = endpoint().gc_inspect()
    observe("released-history-gc", lambda: endpoint().gc_collect(inspect["token"], True))

    # A protocol writer publishes between this preflight and final publication.
    # The first endpoint must not adopt its new ETag or bypass its new root pin.
    receiver = endpoint()
    receiver.preflight(fresh)
    app._copy_push(receiver, files, manifests["fresh"], None)
    rival = intent("side", "tag", "rival", ref="rival")
    publish(rival)
    observe("post-preflight-writer", lambda: receiver.publish(fresh))

    good = state()
    wrong = json.loads(encoded(good))
    wrong["tags"]["review"]["ref_kind"] = "head"
    store.replace_metadata(wrong)
    observe("wrong-pointer-kind", lambda: endpoint().capabilities())
    store.replace_metadata(good)
    wrong = json.loads(encoded(good))
    # A canonical manifest may be shared across ref kinds, but never roots.
    wrong["tags"]["alias"] = {"ref_kind": "tag", **{key: head["pointers"][0][key] for key in ("root", "manifest_sha256", "stream_sha256")},
                              "root": ids["tag-merge"].hex()}
    store.replace_metadata(wrong)
    observe("dedup-root-alias-preflight", lambda: publish(fresh))
    observe("dedup-root-alias-gc", lambda: endpoint().gc_inspect())
    store.replace_metadata(good)
    for label in ("receipt-missing-kind", "receipt-nonabsent", "receipt-foreign-target", "receipt-invalid-id", "pointer-missing-kind"):
        malformed = json.loads(encoded(good))
        value = json.loads(encoded(tag))
        if label == "receipt-missing-kind":
            del value["updates"][0]["kind"]
        elif label == "receipt-nonabsent":
            value["updates"][0]["expected"] = ids["tag-merge"].hex()
        elif label == "receipt-foreign-target":
            value["target"] = {**target, "directory": str(work / "foreign")}
        elif label == "receipt-invalid-id":
            malformed["receipts"]["../invalid"] = cas_receipt(value, 1)
        else:
            del malformed["tags"]["review"]["ref_kind"]
        if label != "pointer-missing-kind":
            malformed["receipts"]["tag"] = cas_receipt(value, 1)
        store.replace_metadata(malformed)
        observe(label, lambda: endpoint().capabilities())
        store.replace_metadata(good)

    # Digest-valid, typed, correctly sized stream with a missing commit parent.
    original_manifest = manifests["tag"].path.read_bytes().splitlines()
    header, root, entries = original_manifest[0].split(), original_manifest[1], original_manifest[2:]
    entries = [line for line in entries if line.split()[1] != ids["tag-parent"].hex().encode()]
    total = HEADER.size + 16 + sum(int(line.split()[3]) for line in entries)
    stream_hash = sha256(HEADER.pack(b"DMLL", 1, 1, 0, len(entries)) + ids["tag-merge"])
    for line in entries:
        stream_hash.update(store.path("pieces/" + line.split()[2].decode()).read_bytes())
    header[3:6] = [str(len(entries)).encode(), str(total).encode(), stream_hash.hexdigest().encode()]
    data = b" ".join(header) + b"\n" + root + b"\n" + b"\n".join(entries) + b"\n"
    digest = sha256(data).hexdigest()
    (store.path("manifests") / digest).write_bytes(data)
    broken = alter_scalar(tag, operation_id="broken", ref="broken", manifest_sha256=digest,
                          stream_sha256=stream_hash.hexdigest())
    observe("missing-parent-native-reject", lambda: endpoint().publish(broken))
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-cas-tags-") as temporary:
        work = Path(temporary).resolve(strict=True)
        observations = [{"attempts": workflow(work)}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observations[0]["attempts"]]], observations, verdicts)
    print(f"typed CAS publication/retention: {len(observations[0]['attempts'])} observations accepted by Quint")


if __name__ == "__main__":
    main()
