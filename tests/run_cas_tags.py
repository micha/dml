"""Observe packed native tag publication, all-parent fetch and receipt-free GC.

The disk fixture is transport-only. Quint owns verdicts. No AWS/SDK, IAM/TLS or
hostile filesystem/concurrent-server claim follows from these observations.
"""
import argparse
from contextlib import contextmanager
from hashlib import sha256
import json
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from daggerml import core, _incremental_sync as app
from daggerml._object_store import ObjectStoreEndpoint
from daggerml._incremental_files import native_manifest
from daggerml._sync_files import SyncError, encoded, repository
from check_remote_adapter import seed
from operation_fixtures import scalar, receipt as cas_receipt, alter_scalar
from pack_vectors import encode as encode_pack, FOOTER
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


class DiskStore:
    gc_supported = True
    batch_max = 256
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
        current = f'"revision-{self.revision}"' if self.path("metadata.json").exists() else None
        if current != expected:
            return False
        self.path("metadata.json").write_bytes(data)
        self.revision += 1
        return True

    def head(self, key):
        path = self.path(key)
        return {"size": path.stat().st_size, "sha256": sha256(path.read_bytes()).hexdigest()} if path.exists() else None

    def head_batch(self, keys):
        assert 0 < len(keys) <= 256
        self.events.append("head_batch")
        return [self.head(key) for key in keys]

    def get(self, key, stream, limit, *, range=None):
        self.events.append("range" if range is not None else "get")
        path = self.path(key)
        if not path.exists():
            raise SyncError("not_found", "missing fixture immutable object")
        data = path.read_bytes()
        if range is not None:
            start, end = range
            assert 0 <= start <= end < len(data)
            data = data[start:end + 1]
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
            return False
        return True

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


def workflow(work):
    source = work / "source"
    ids, records, _ = seed(source)
    source_before = (source / "data.mdb").read_bytes()
    store = DiskStore(work / "objects")
    target = {"backend": "testcas", "directory": str(store.directory)}
    args = SimpleNamespace(map_size=app.MAP_SIZE, piece_budget=None, timeout=10,
                           runtime_options=None, pack_cache=work / "cache")
    aliases = {value.hex(): name for name, value in ids.items()}
    rows = []
    publication_serial = 0

    def endpoint():
        return ObjectStoreEndpoint(store, target, app.MAP_SIZE, pack_cache=args.pack_cache)

    @contextmanager
    def transport(*_args, **_kwargs):
        yield endpoint()

    def state():
        path = store.path("metadata.json")
        return json.loads(path.read_bytes()) if path.exists() else {"heads": {}, "packs": {}, "tags": {}, "receipts": {}}

    def intent(label, kind, operation, ref="review", expected=None):
        with repository(source, app.MAP_SIZE) as handle:
            txn = core.txn_begin(handle, core.TXN_READ)
            try:
                core.cas_source_validate(txn, (ids[label],))
            finally:
                core.txn_abort(txn)
        selected = {"root": ids[label].hex(), "stream_sha256": None, "manifest_sha256": None}
        return scalar("push", target, kind, ref, ids[expected].hex() if expected else None,
                      selected, operation_id=operation, repository=source, label=None)

    def publish(value, *, handle=None):
        nonlocal publication_serial
        publication_serial += 1
        path = work / ("state-" + value["operation_id"] + "-" + str(publication_serial))
        path.mkdir()
        app.save_state(path, value)
        with patch.object(app, "endpoint", transport):
            return app.resume(path, args, local_handle=handle)

    def immutable():
        return {path.relative_to(store.directory).as_posix(): sha256(path.read_bytes()).hexdigest()
                for path in store.directory.rglob("*") if path.is_file() and path.name != "metadata.json"}

    def observe(label, call):
        before, previous = state(), immutable()
        path = store.path("metadata.json")
        raw = path.read_bytes() if path.exists() else None
        start = len(store.events)
        status, value = "ok", None
        try:
            value = call()
        except (core.Error, SyncError) as error:
            status = error.status if isinstance(error, SyncError) else error.args[0]
        after, current = state(), immutable()
        now = path.read_bytes() if path.exists() else None
        events = store.events[start:]
        def refs(snapshot, key):
            def root(value):
                return aliases.get(value, value) if isinstance(value, str) else "malformed"
            return [name + ":" + root(value) for name, value in sorted(snapshot.get(key, {}).items())]
        rows.append({"label": label, "status": status,
                     "headsPreserved": before.get("heads") == after.get("heads"),
                     "tagsPreserved": before.get("tags") == after.get("tags"),
                     "receiptsPreserved": before.get("receipts") == after.get("receipts"),
                     "metadataPreserved": raw == now, "immutablePreserved": previous == current,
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

    store.replace_metadata({"profile": "dml-cas-typed-refs-v1", "inventory_scope": "typed-sha256", "version": 2,
                            "heads": {}, "tags": {}, "receipts": {}})
    observe("old-layout", lambda: endpoint().tip("review"))
    store.path("metadata.json").unlink()
    head = intent("base", "head", "head")
    tag = intent("tag-merge", "tag", "tag")
    duplicate = intent("tag-merge", "tag", "duplicate")
    historical = intent("divergent", "tag", "historical", ref="historical")
    observe("head-create", lambda: publish(head))
    head_packs = set(state()["packs"])
    observe("tag-create", lambda: publish(tag))
    tag_pack, = set(state()["packs"]) - head_packs
    observe("same-tip-tag", lambda: publish(duplicate))
    observe("nonabsent-tag", lambda: publish(alter_scalar(duplicate, expected=ids["tag-merge"].hex())))
    observe("kind-collision", lambda: endpoint().lookup({**tag, "operation_id": "head"}))
    receipt = observe("typed-inspection", lambda: endpoint().inspect_receipt("tag"))
    observe("tag-receipt-prune", lambda: endpoint().prune_receipt("tag", receipt["token"]))

    warm = intent("base", "head", "warm", ref="warm")
    cached = intent("base", "head", "cache", ref="cache")
    observe("warm-indexes", lambda: publish(warm))
    damaged = store.path("packs/" + tag_pack)
    original = damaged.read_bytes()
    damaged.unlink()
    # Verified hot membership does not authorize a repair or an old-body HEAD
    # preflight. Independent default GC still detects the missing catalog body.
    observe("missing-pack-no-repair", lambda: publish(cached))
    observe("missing-tag-gc", lambda: endpoint().gc_inspect())
    damaged.write_bytes(original)
    inspection = observe("tag-only-gc-inspect", lambda: endpoint().gc_inspect())
    observe("tag-only-gc-collect", lambda: endpoint().gc_collect(inspection["token"], True))

    def readback():
        local = work / "readback"
        with repository(local, app.MAP_SIZE, create=True) as handle:
            txn = core.txn_begin(handle, core.TXN_WRITE)
            try:
                core.txn_remote_create(txn, b"origin", b"testcas", encoded({"directory": str(store.directory)}))
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)
        selected = endpoint().select_tag("review", ids["tag-merge"].hex())
        value = scalar("fetch", target, "tag", "review", None, selected, repository=local, label="origin")
        value["local"]["definition"] = {"backend": "testcas", "target": {"directory": str(store.directory)}}
        saved = work / "readback-state"
        saved.mkdir()
        app.save_state(saved, value)
        with patch.object(app, "endpoint", transport):
            app.resume(saved, args)
        with repository(local, app.MAP_SIZE) as handle:
            txn = core.txn_begin(handle, core.TXN_READ)
            try:
                result = {"nativeHeads": len(core.txn_ref_list(txn)), "nativeTags": len(core.txn_tag_list(txn)),
                          "nativeTracking": aliases.get(core.txn_tracking_tag_get(txn, b"origin", b"review").hex(), "unknown"),
                          "nativeMatches": 0, "nativeRecords": 0}
                for (kind, identifier), (packed, label) in records.items():
                    if label in ("base", "side", "tag-parent", "tag-merge"):
                        actual = core.txn_get_datum(txn, identifier) if kind == core.REC_DATUM else core.txn_get_object(txn, kind, identifier)
                        result["nativeMatches"] += actual == packed
                        result["nativeRecords"] += 1
                return result
            finally:
                core.txn_abort(txn)
    observe("all-parent-native-readback", readback)
    previous_packs = set(state()["packs"])
    observe("historical-tag-create", lambda: publish(historical))
    historical_pack, = set(state()["packs"]) - previous_packs
    saved = state()
    del saved["tags"]["historical"]
    del saved["packs"][historical_pack]  # Fixture simulates a later catalog replacement; not M05 repack.
    store.replace_metadata(saved)
    only_pack = store.path("packs/" + historical_pack)
    original = only_pack.read_bytes()
    only_pack.unlink()
    observe("receipt-only-payload-free", lambda: endpoint().lookup(historical))
    only_pack.write_bytes(original)
    inspection = observe("receipt-only-gc-inspect", lambda: endpoint().gc_inspect())
    observe("receipt-only-gc-collect", lambda: endpoint().gc_collect(inspection["token"], True))
    observe("typed-historical-recovery", lambda: endpoint().lookup(historical))
    record = endpoint().inspect_receipt("historical")
    observe("historical-prune", lambda: endpoint().prune_receipt("historical", record["token"]))
    inspection = endpoint().gc_inspect()
    observe("released-history-gc", lambda: endpoint().gc_collect(inspection["token"], True))

    fresh = intent("side", "head", "fresh", ref="fresh")
    rival = intent("side", "tag", "rival", ref="rival")
    data = work / "one-shot-data"
    data.mkdir()
    with repository(source, app.MAP_SIZE) as handle:
        etag, metadata = store.get_metadata()
        snapshot = core.cas_snapshot_open(metadata, etag.encode("ascii"), encoded(target))
        plan = core.cas_publication_open(snapshot, encoded(fresh), handle, data, args.pack_cache,
                                         None, app.MAP_SIZE, 100)
        core.cas_snapshot_close(snapshot)
        try:
            core.cas_publication_prepare(plan, endpoint().fetch)
            for index in range(core.cas_publication_pack_count(plan)):
                pack, path = core.cas_publication_pack(plan, index)
                native_manifest(core.cas_publication_stage, plan, pack, path, endpoint().available,
                                lambda: None, endpoint().put)
            publish(rival, handle=handle)
            observe("post-preflight-writer", lambda: native_manifest(core.cas_publication_publish,
                    plan, lambda: None, endpoint()._driver_publish, 101))
        finally:
            core.cas_publication_close(plan)

    good = state()
    for label in ("wrong-raw-tag", "descriptor-bounds", "receipt-missing-kind", "receipt-nonabsent",
                  "receipt-foreign-target", "receipt-invalid-id", "receipt-payload-mode"):
        malformed = json.loads(encoded(good))
        value = json.loads(encoded(tag))
        if label == "wrong-raw-tag":
            malformed["tags"]["review"] = {"root": ids["tag-merge"].hex()}
        elif label == "descriptor-bounds":
            malformed["packs"][tag_pack]["index_offset"] = malformed["packs"][tag_pack]["size"]
        elif label == "receipt-missing-kind":
            del value["updates"][0]["kind"]
        elif label == "receipt-nonabsent":
            value["updates"][0]["expected"] = ids["tag-merge"].hex()
        elif label == "receipt-foreign-target":
            value["target"] = {**target, "directory": str(work / "foreign")}
        elif label == "receipt-invalid-id":
            malformed["receipts"]["../invalid"] = cas_receipt(value, 1)
        else:
            value["stream_sha256"] = "0" * 64
        if label not in ("wrong-raw-tag", "descriptor-bounds"):
            malformed["receipts"]["tag"] = cas_receipt(value, 1)
        store.replace_metadata(malformed)
        observe(label, lambda: endpoint().tip("review"))
        store.replace_metadata(good)

    # Independent DMLK bytes retain root membership but omit one external commit
    # parent. Shallow index/HEAD audit must not claim a complete-closure proof.
    selected = []
    for (kind, identifier), (packed, label) in records.items():
        if label in ("base", "side", "tag-parent", "tag-merge") and identifier != ids["tag-parent"]:
            selected.append((kind, identifier, struct.pack("<HHI16s", kind, 0, len(packed), identifier) + packed))
    body = encode_pack(selected)
    digest = sha256(body).hexdigest()
    _, _, offset, _, count, _ = FOOTER.unpack_from(body, len(body) - FOOTER.size)
    store.path("packs/" + digest).write_bytes(body)
    broken = json.loads(encoded(good))
    del broken["packs"][tag_pack]
    broken["packs"][digest] = {"size": len(body), "index_offset": offset,
                                "index_sha256": sha256(body[offset:]).hexdigest(), "records": count}
    store.replace_metadata(broken)
    observe("default-membership-not-closure", lambda: endpoint().gc_inspect())
    observe("missing-parent-native-reject", lambda: endpoint().gc_inspect(deep=True))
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
    print(f"Packed CAS tags/receipt-free retention: {len(observations[0]['attempts'])} observations accepted by Quint")


if __name__ == "__main__":
    main()
