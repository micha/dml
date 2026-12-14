"""Observe native packed sync through a counted conditional SDK transport fixture.

No host publication planner or manifest bridge. Independent Quint rules own
outcomes, exact request budgets, immutable reuse and receive atomicity.
"""
import argparse
from base64 import b64encode
from contextlib import contextmanager
import hashlib
from io import BytesIO
import json
from pathlib import Path
import shutil
import struct
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch
import zlib

from daggerml import core, remotes, _incremental_sync as app
from daggerml._sync_files import SyncError, encoded, file_hash, repository
from incremental_s3_bridge import S3Endpoint
from native_stream_helpers import export_commit, import_expected
from operation_fixtures import scalar, receipt
from sync_test_helpers import seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command
from s3_fixture import BUCKET, METADATA, PREFIX, REGION, ServiceError, Store

MODES = ("changed-shared", "same-tip", "cold-index", "missing-old-hot", "corrupt-old-hot",
         "missing-other-head-hot", "historical-unretained", "missing-old-cold", "corrupt-index-cold",
         "wrong-index-hash-cold", "stale", "created-false", "created-false-corrupt-body",
         "created-false-missing-body", "created-false-wrong-head-hash",
         "created-false-missing-head-checksum", "created-false-wrong-head-size",
         "created-true-no-readback", "old-missing-after-new", "old-corrupt-after-new",
         "immutable-timeout", "metadata-race", "lost-ack", "fetch-warm", "fetch-cold",
         "fetch-missing-source", "fetch-corrupt-source", "fetch-complete-local", "fetch-complete-local-missing")


def frame_keys(data, offset=0):
    rows = []
    while offset < len(data):
        kind, reserved, length, identity = struct.unpack_from("<HHI16s", data, offset)
        if reserved or offset+24+length > len(data): raise ValueError("fixture frame extent")
        rows.append(f"{kind}:{identity.hex()}"); offset += 24+length
    return sorted(rows)


def stream_keys(data):
    roots, = struct.unpack_from("<I", data, 8)
    return frame_keys(data, 24+16*roots)


def pack_keys(data):
    index_offset, = struct.unpack_from("<Q", data, len(data)-24)
    offset, rows = 12, []
    while offset < index_offset:
        length, decoded, codec = struct.unpack_from("<III", data, offset)
        offset += 12; payload = data[offset:offset+length]; offset += length
        raw = zlib.decompress(payload) if codec == 1 else payload
        if codec not in (0, 1) or len(raw) != decoded: raise ValueError("fixture chunk extent")
        rows.extend(frame_keys(raw))
    if offset != index_offset: raise ValueError("fixture pack body boundary")
    return sorted(rows)


class CountedBody(BytesIO):
    def __init__(self, body, store, family):
        super().__init__(body); self.store, self.family = store, family
    def read(self, size=-1):
        data = super().read(size); self.store.bodies[self.family] += len(data); return data


class IncrementalStore(Store):
    def __init__(self, directory):
        super().__init__(directory)
        self.events, self.head_faults, self.uploaded = [], {}, []
        self.bodies = dict.fromkeys(("pack_get", "pack_put", "meta_get", "meta_put"), 0)
        self.mode, self.old_key, self.injected, self.upload_size = "", "", False, 0

    def path(self, key):
        if key == METADATA: return self.directory / "metadata.json"
        prefix = PREFIX+"/packs/"
        if not key.startswith(prefix) or len(key.removeprefix(prefix)) != 64:
            raise ValueError("unexpected packed fixture key")
        return self.directory / ("packs-"+key.removeprefix(prefix))

    def get_object(self, **kwargs):
        family = "meta" if kwargs["Key"] == METADATA else "pack"
        self.events.append({"op": "get", "family": family, "key": kwargs["Key"], "range": kwargs.get("Range", "")})
        result = super().get_object(**kwargs)
        result["Body"] = CountedBody(result["Body"].read(), self, family+"_get")
        return result

    def head_object(self, *, Bucket, Key, ChecksumMode):
        if Bucket != BUCKET or ChecksumMode != "ENABLED": raise ValueError("HEAD operands")
        self.events.append({"op": "head", "family": "pack", "key": Key, "range": ""})
        path = self.path(Key)
        if not path.is_file(): raise ServiceError("NoSuchKey", 404)
        body = path.read_bytes()
        result = {"ContentLength": len(body), "ChecksumType": "FULL_OBJECT",
                  "ChecksumSHA256": b64encode(hashlib.sha256(body).digest()).decode("ascii"),
                  "ResponseMetadata": {"HTTPStatusCode": 200}}
        fault = self.head_faults.get(Key)
        if fault == "wrong-head-hash": result["ChecksumSHA256"] = b64encode(bytes(32)).decode("ascii")
        elif fault == "missing-head-checksum": del result["ChecksumSHA256"]
        elif fault == "wrong-head-size": result["ContentLength"] += 1
        return result

    def put_object(self, *, Body, Key, **kwargs):
        body = Body.read() if hasattr(Body, "read") else Body
        length = kwargs.pop("ContentLength", None)
        if length is not None and length != len(body): raise ValueError("PUT ContentLength")
        family = "meta" if Key == METADATA else "pack"
        self.events.append({"op": "put", "family": family, "key": Key, "range": ""})
        self.bodies[family+"_put"] += len(body)
        if family == "pack":
            self.uploaded.extend(pack_keys(body)); self.upload_size = len(body)
            # External fixture races conditional creation; no publication plan
            # is constructed here. The real native plan chose these bytes.
            if self.mode.startswith("created-false"):
                self.injected = True
                if self.mode == "created-false-missing-body": raise ServiceError("PreconditionFailed", 412)
                existing = body[:-1]+bytes([body[-1]^1]) if self.mode == "created-false-corrupt-body" else body
                self.replace(Key, existing)
                if self.mode.startswith("created-false-") and "head" in self.mode:
                    self.head_faults[Key] = self.mode.removeprefix("created-false-")
            result = super().put_object(Body=body, Key=Key, **kwargs)
            if self.mode in ("old-missing-after-new", "old-corrupt-after-new"):
                self.injected = True; old = self.path(self.old_key)
                if self.mode == "old-missing-after-new": old.unlink()
                else:
                    data = old.read_bytes(); old.write_bytes(data[:-1]+bytes([data[-1]^1]))
            return result
        return super().put_object(Body=body, Key=Key, **kwargs)


def invoke(call):
    try: return "ok", call()
    except SyncError as error: return error.status, ""
    except core.Error as error: return error.args[0], ""


def observe(mode, directory):
    source = directory / "source"; ids, base = seed(source)
    store = IncrementalStore(directory / "objects")
    target = {"backend": "s3", "bucket": BUCKET, "prefix": PREFIX, "region": REGION}
    args = SimpleNamespace(map_size=app.MAP_SIZE, piece_budget=None, timeout=10,
                           runtime_options={}, pack_cache=directory / "pack-cache")
    @contextmanager
    def endpoint(*_args, **_kwargs):
        remote = S3Endpoint(BUCKET, PREFIX, REGION, app.MAP_SIZE, _client=store, pack_cache=args.pack_cache)
        remote.store.batch_max = 3
        yield remote
    with repository(source, app.MAP_SIZE) as source_handle, patch.object(app, "endpoint", endpoint):
        golden_base = stream_keys(base)
        golden_merge = stream_keys(export_commit(source_handle, ids["merge"]))
        def saved(name, root="base", expected=None, ref="review"):
            tx = core.txn_begin(source_handle, core.TXN_READ)
            try: core.cas_source_validate(tx, (ids[root],))
            finally: core.txn_abort(tx)
            selected = {"root": ids[root].hex(), "stream_sha256": None, "manifest_sha256": None}
            intent = scalar("push", target, "head", ref, ids[expected].hex() if expected else None,
                            selected, operation_id=name, repository=source, label=None)
            path = directory / name; path.mkdir(); app.save_state(path, intent); return path
        setup = []
        for name, expected, ref in (("initial", None, "review"), ("other", None, "other"), ("extra", "base", "review")):
            path = saved(name, expected=expected, ref=ref)
            setup.append(invoke(lambda: app.resume(path, args, local_handle=source_handle))[0])
        metadata = json.loads(store.path(METADATA).read_bytes())
        digest, descriptor = next(iter(metadata["packs"].items()))
        store.old_key = PREFIX+"/packs/"+digest
        old_size, old_tail = descriptor["size"], descriptor["size"]-descriptor["index_offset"]
        if mode == "historical-unretained":
            absent = {"root": "1"*32, "stream_sha256": None, "manifest_sha256": None}
            metadata["receipts"]["historical"] = receipt(scalar("push", target, "head", "gone", None, absent,
                                                               operation_id="historical"), 1)
            store.replace(METADATA, encoded(metadata))
        cold = mode in ("cold-index", "missing-old-cold", "corrupt-index-cold", "wrong-index-hash-cold", "fetch-cold")
        if cold: shutil.rmtree(args.pack_cache)
        if mode in ("missing-old-hot", "missing-other-head-hot", "missing-old-cold", "fetch-missing-source", "fetch-complete-local-missing"):
            store.path(store.old_key).unlink()
        elif mode in ("corrupt-old-hot", "corrupt-index-cold", "fetch-corrupt-source"):
            body = store.path(store.old_key).read_bytes(); store.path(store.old_key).write_bytes(body[:-1]+bytes([body[-1]^1]))
        elif mode == "wrong-index-hash-cold":
            metadata["packs"][digest]["index_sha256"] = "0"*64; store.replace(METADATA, encoded(metadata))
        fetching = mode.startswith("fetch-")
        changed = saved("changed", "base" if mode == "same-tip" or fetching else "merge",
                        "side" if mode == "stale" else None if mode == "missing-other-head-hot" else "base",
                        "fresh" if mode == "missing-other-head-hot" else "review")
        receiver = None; native_before = ""; tracking = "unobserved"
        if fetching:
            receiver = directory / "local"
            with repository(receiver, app.MAP_SIZE, create=True) as handle:
                if mode.startswith("fetch-complete-local"): import_expected(handle, base, b"private", None)
                remotes.add_remote(handle, b"upstream", b"s3", {key: value for key, value in target.items() if key != "backend"})
            native_before = file_hash(receiver / "data.mdb", 1 << 40)[0]
            changed = directory / "fetch"; changed.mkdir()
            value = scalar("fetch", target, "head", "review", None,
                           {"root": ids["base"].hex(), "stream_sha256": None, "manifest_sha256": None},
                           operation_id="fetch", repository=receiver)
            value["local"]["definition"] = {"backend": "s3", "target": {key: val for key, val in target.items() if key != "backend"}}
            app.save_state(changed, value)
        nested = ""
        if mode == "metadata-race":
            racer = saved("racer", ref="unrelated")
            def race():
                nonlocal nested
                nested, _ = invoke(lambda: app.resume(racer, args, local_handle=source_handle))
            store.before_publish = race
        elif mode == "lost-ack": store.publish_fault = "lost_ack"
        elif mode == "immutable-timeout": store.upload_fault = "lost_ack"
        before = store.snapshot(); store.events.clear(); store.requests.clear(); store.uploaded.clear()
        store.bodies = dict.fromkeys(store.bodies, 0); store.mode = mode; store.upload_size = 0
        if fetching:
            with repository(receiver, app.MAP_SIZE) as handle:
                status, root = invoke(lambda: app.resume(changed, args, local_handle=handle))
                tx = core.txn_begin(handle, core.TXN_READ)
                try:
                    try: tracking = core.txn_tracking_ref_get(tx, b"upstream", b"review").hex()
                    except core.Error as error: tracking = error.args[0]
                    stats = core.txn_stats(tx)
                    local_objects = sum(stats[name] for name in ("datums", "nodes", "dags", "trees", "commits"))
                finally: core.txn_abort(tx)
        else:
            status, root = invoke(lambda: app.resume(changed, args, local_handle=source_handle)); local_objects = 0
        native_unchanged = not fetching or native_before == file_hash(receiver / "data.mdb", 1 << 40)[0]
        after = store.snapshot(); metadata = json.loads(store.path(METADATA).read_bytes())
        events, body_counts, uploaded = list(store.events), store.bodies.copy(), sorted(store.uploaded)
        old_after = after.get(store.path(store.old_key).name)
        old_before = before.get(store.path(store.old_key).name)
    lookup, lookup_payload, lookup_metadata = "", 0, 0
    if mode == "lost-ack":
        for path in store.directory.glob("packs-*"): path.unlink()
        shutil.rmtree(changed / "data"); shutil.rmtree(source)
        store.events.clear(); old_bodies = store.bodies.copy()
        with patch.object(app, "endpoint", endpoint): lookup, _ = invoke(lambda: app.resume(changed, args, lookup=True))
        lookup_payload = store.bodies["pack_get"]-old_bodies["pack_get"]+store.bodies["pack_put"]-old_bodies["pack_put"]
        lookup_metadata = sum(row["op"] == "get" and row["family"] == "meta" for row in store.events)
    aliases = {value.hex(): label for label, value in ids.items()}
    return {"mode": mode, "setup": setup, "status": status, "root": aliases.get(root, root),
            "head": aliases.get(metadata["heads"]["review"], "other"),
            "initialReceipt": "initial" in metadata["receipts"], "changedReceipt": "changed" in metadata["receipts"],
            "racerReceipt": "racer" in metadata["receipts"], "historicalReceipt": "historical" in metadata["receipts"],
            "other": metadata["heads"].get("other") == ids["base"].hex(),
            "fresh": metadata["heads"].get("fresh") == ids["merge"].hex(),
            "racer": metadata["heads"].get("unrelated") == ids["base"].hex(),
            "metadataChanged": before.get("metadata.json") != after.get("metadata.json"),
            "oldUnchanged": old_before == old_after, "oldSize": old_size, "oldTail": old_tail,
            "packPutBytes": body_counts["pack_put"], "packGetBytes": body_counts["pack_get"],
            "uploadSize": store.upload_size, "uploaded": uploaded,
            "goldenBase": golden_base, "goldenMerge": golden_merge,
            "packPuts": sum(row["op"] == "put" and row["family"] == "pack" for row in events),
            "metadataPuts": sum(row["op"] == "put" and row["family"] == "meta" for row in events),
            "metadataGets": sum(row["op"] == "get" and row["family"] == "meta" for row in events),
            "rangeGets": sum(row["op"] == "get" and row["family"] == "pack" and bool(row["range"]) for row in events),
            "fullGets": sum(row["op"] == "get" and row["family"] == "pack" and not row["range"] for row in events),
            "heads": sum(row["op"] == "head" for row in events),
            "postPutGets": sum(row["op"] == "get" and row["family"] == "pack" for row in events[next((i+1 for i,row in enumerate(events) if row["op"] == "put" and row["family"] == "pack"), len(events)):]),
            "nested": nested, "lookup": lookup, "lookupPayload": lookup_payload, "lookupMetadata": lookup_metadata,
            "tracking": aliases.get(tracking, tracking), "nativeUnchanged": native_unchanged, "localObjects": local_objects,
            "injected": store.injected}


def main():
    parser = argparse.ArgumentParser(description=__doc__); add_quint_arguments(parser)
    parser.add_argument("rules", type=Path); parser.add_argument("--evidence", type=Path); args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-packed-s3-") as tmp:
        directory = Path(tmp).resolve(); rows = []
        for mode in MODES:
            work = directory / mode; work.mkdir(); rows.append(observe(mode, work))
        observations = [{"attempts": rows}]
        if args.evidence: args.evidence.write_text(json.dumps(observations, indent=2)+"\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": mode, "args": []} for mode in MODES]], observations, verdicts)
    print(f"packed S3: {len(rows)} native SDK-fixture histories accepted by independent Quint")


if __name__ == "__main__": main()
