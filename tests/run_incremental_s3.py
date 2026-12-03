"""Observe incremental S3 preflight, complete validation and guarded publication.

Disk conditional/checksum transport fixture only; Quint owns behavior verdicts.
Installed SDK/SigV4 and real subprocess evidence are a separate consumer check.
"""
import argparse
from base64 import b64encode
from contextlib import contextmanager
import hashlib
from io import BytesIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from daggerml import core, incremental_sync as app
from daggerml._incremental_files import capture
from daggerml._incremental_s3 import S3Endpoint
from daggerml._sync_files import Files, SyncError, encoded, file_hash, repository
from run_full_sync import seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command
from s3_fixture import BUCKET, METADATA, PREFIX, REGION, ServiceError, Store

MODES = ("changed-shared", "same-tip", "missing-old", "corrupt-old", "missing-other-head", "missing-historical-manifest", "stale",
         "wrong-head-hash", "missing-head-checksum", "wrong-head-size", "metadata-race", "lost-ack",
         "fetch-missing-source", "fetch-corrupt-source")


class CountedBody(BytesIO):
    def __init__(self, body, store, family, key):
        super().__init__(body)
        self.store, self.family, self.key = store, family, key

    def read(self, size=-1):
        data = super().read(size)
        self.store.bodies[self.family] += len(data)
        if self.family == "manifest_get":
            self.store.manifest_reads[self.key] = self.store.manifest_reads.get(self.key, 0) + len(data)
        return data


class IncrementalStore(Store):
    def __init__(self, directory):
        super().__init__(directory)
        self.bodies = {name: 0 for name in ("piece_get", "piece_put", "manifest_get", "manifest_put", "meta_get", "meta_put")}
        self.head_faults = {}
        self.phase = "transfer"
        self.preflight_sequence = 0
        self.head_requests = []
        self.manifest_reads = {}

    def path(self, key):
        if key == METADATA:
            return self.directory / "metadata.json"
        pieces = key.split("/")
        if len(pieces) != 4 or "/".join(pieces[:2]) != PREFIX or pieces[2] not in ("pieces", "manifests"):
            raise ValueError("unexpected incremental fixture key")
        return self.directory / (pieces[2] + "-" + pieces[3])

    @staticmethod
    def family(key):
        return "meta" if key == METADATA else "piece" if "/pieces/" in key else "manifest"

    def get_object(self, **kwargs):
        result = super().get_object(**kwargs)
        body = result["Body"].read()
        result["Body"] = CountedBody(body, self, self.family(kwargs["Key"]) + "_get", kwargs["Key"])
        return result

    def head_object(self, *, Bucket, Key, ChecksumMode):
        if Bucket != BUCKET or ChecksumMode != "ENABLED":
            raise ValueError("unexpected HEAD operands")
        self.requests.append("head")
        self.head_requests.append((self.phase, Key))
        path = self.path(Key)
        if not path.is_file():
            raise ServiceError("NoSuchKey", 404)
        body = path.read_bytes()
        result = {"ContentLength": len(body), "ChecksumType": "FULL_OBJECT",
                  "ChecksumSHA256": b64encode(hashlib.sha256(body).digest()).decode("ascii"),
                  "ResponseMetadata": {"HTTPStatusCode": 200}}
        fault = self.head_faults.get(Key)
        if fault == "wrong-head-hash":
            result["ChecksumSHA256"] = b64encode(bytes(32)).decode("ascii")
        elif fault == "missing-head-checksum":
            del result["ChecksumSHA256"]
        elif fault == "wrong-head-size":
            result["ContentLength"] += 1
        return result

    def put_object(self, *, Body, Key, **kwargs):
        length = kwargs.pop("ContentLength", None)
        body = Body.read() if hasattr(Body, "read") else Body
        if length is not None and length != len(body):
            raise ValueError("fixture PUT ContentLength differs")
        self.bodies[self.family(Key) + "_put"] += len(body)
        return super().put_object(Body=body, Key=Key, **kwargs)


def observe(mode, directory):
    source = directory / "source"
    ids, _ = seed(source)
    store = IncrementalStore(directory / "objects")
    target = {"backend": "s3", "bucket": BUCKET, "prefix": PREFIX, "region": REGION}
    args = SimpleNamespace(map_size=app.MAP_SIZE, piece_budget=None)

    @contextmanager
    def endpoint(_target, _args, cache=None):
        remote = S3Endpoint(BUCKET, PREFIX, REGION, app.MAP_SIZE, cache, _client=store,
                            manifest_cache=directory / "manifest-cache")
        original = remote.preflight
        def preflight(intent):
            store.preflight_sequence += 1
            before, store.phase = store.phase, f"preflight-{store.preflight_sequence}"
            try:
                return original(intent)
            finally:
                store.phase = before
        remote.preflight = preflight
        yield remote

    def state(name, selected, expected, operation, ref="review"):
        path = directory / name
        path.mkdir()
        files = Files(path / "data")
        manifest = capture(source, ids[selected], files, app.MAP_SIZE)
        intent = {"profile": app.PROFILE, "action": "push", "target": target, "ref": ref,
                  "expected": ids[expected].hex() if expected else None, "root": manifest.root,
                  "stream_sha256": manifest.stream_hash, "manifest_sha256": manifest.digest,
                  "operation_id": operation}
        app.save_state(path, intent)
        return path, manifest

    def invoke(call):
        try:
            return "ok", call()
        except core.Error as error:
            return error.args[0], ""
        except SyncError as error:
            return error.status, ""

    with patch.object(app, "endpoint", endpoint):
        initial, old_manifest = state("initial", "base", None, "initial")
        setup_status, _ = invoke(lambda: app.resume(initial, args))
        # Distinct protocol publications create two heads and three retained
        # receipts sharing one complete manifest/closure before the measured run.
        other, _ = state("other", "base", None, "other", "other")
        extra, _ = state("extra", "base", "base", "extra")
        for saved in (other, extra):
            extra_status, _ = invoke(lambda: app.resume(saved, args))
            if extra_status != "ok":
                setup_status = extra_status
        if mode == "missing-historical-manifest":
            middle, _ = state("middle", "merge", "base", "middle")
            middle_status, _ = invoke(lambda: app.resume(middle, args))
            if middle_status != "ok":
                setup_status = middle_status
            store.path(f"{PREFIX}/manifests/{old_manifest.digest}").unlink()
        fetching = mode.startswith("fetch-")
        changed, manifest = state("changed", "base" if mode == "same-tip" or fetching else "merge",
                                  "side" if mode == "stale" else "merge" if mode == "missing-historical-manifest"
                                  else None if mode == "missing-other-head" else "base", "changed",
                                  "fresh" if mode == "missing-other-head" else "review")
        shared_digest, _ = next(old_manifest.rows())
        shared_key = f"{PREFIX}/pieces/{shared_digest}"
        if mode in ("missing-old", "missing-other-head", "fetch-missing-source"):
            store.path(shared_key).unlink()
        elif mode in ("corrupt-old", "fetch-corrupt-source"):
            original = store.path(shared_key).read_bytes()
            store.path(shared_key).write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
        elif mode in ("wrong-head-hash", "missing-head-checksum", "wrong-head-size"):
            store.head_faults[shared_key] = mode
        local, native_before, tracking = None, "", "unobserved"
        if fetching:
            local = directory / "local"
            with repository(source, app.MAP_SIZE) as handle:
                base = core.repo_export_commit(handle, ids["base"])
            with repository(local, app.MAP_SIZE, create=True) as handle:
                core.repo_import_commit_expected(handle, base, b"private", None)
            native_before = file_hash(local / "data.mdb", 1 << 40)[0]
            changed = directory / "fresh-fetch"
            changed.mkdir()
            app.save_state(changed, {"profile": app.PROFILE, "action": "fetch", "target": target,
                "ref": "review", "expected": None, "root": old_manifest.root,
                "stream_sha256": old_manifest.stream_hash, "manifest_sha256": old_manifest.digest,
                "local_repository": str(local), "remote_label": "upstream"})
        nested_status = ""
        if mode == "metadata-race":
            racer, _ = state("racer", "base", None, "racer", "unrelated")
            def race():
                nonlocal nested_status
                nested_status, _ = invoke(lambda: app.resume(racer, args))
            store.before_publish = race
        elif mode == "lost-ack":
            store.publish_fault = "lost_ack"
        before = store.snapshot()
        store.requests.clear()
        store.head_requests.clear()
        store.manifest_reads.clear()
        store.bodies = dict.fromkeys(store.bodies, 0)
        status, root = invoke(lambda: app.resume(changed, args))
        native_unchanged = True
        if fetching:
            with repository(local, app.MAP_SIZE) as handle:
                txn = core.txn_begin(handle, core.TXN_READ)
                try:
                    try:
                        tracking = core.txn_tracking_ref_get(txn, b"upstream", b"review").hex()
                    except core.Error as error:
                        tracking = error.args[0]
                finally:
                    core.txn_abort(txn)
            native_unchanged = native_before == file_hash(local / "data.mdb", 1 << 40)[0]
        after = store.snapshot()
        body_counts, requests = store.bodies.copy(), store.requests.copy()
        preflights = {}
        for phase, key in store.head_requests:
            if phase.startswith("preflight-"):
                preflights.setdefault(phase, []).append(key)
        preflight_duplicates = sum(len(keys) - len(set(keys)) for keys in preflights.values())
        preflight_heads = sum(len(keys) for keys in preflights.values())
        metadata = json.loads(store.path(METADATA).read_bytes())
        pointer = metadata["heads"]["review"]["root"]
        lookup_status, lookup_payload = "", 0
        if mode == "lost-ack":
            # Historical lookup must not consult payload, even after fixture-
            # owned content is removed. This is not a remote-GC API.
            for path in store.directory.glob("pieces-*"):
                path.unlink()
            for path in (changed / "data").glob("pieces/*"):
                path.unlink()
            old_bodies = sum(store.bodies.values())
            old_metadata = store.bodies["meta_get"]
            lookup_status, _ = invoke(lambda: app.resume(changed, args, lookup=True))
            lookup_payload = sum(store.bodies.values()) - old_bodies - (store.bodies["meta_get"] - old_metadata)
        return {"mode": mode, "setup": setup_status, "status": status,
                "root": "base" if root == ids["base"].hex() else "merge" if root == ids["merge"].hex() else root,
                "head": "base" if pointer == ids["base"].hex() else "merge" if pointer == ids["merge"].hex() else pointer,
                "changedReceipt": "changed" in metadata["receipts"], "initialReceipt": "initial" in metadata["receipts"],
                "racerReceipt": "racer" in metadata["receipts"], "other": metadata["heads"].get("unrelated", {}).get("root") == ids["base"].hex(),
                "originalOther": metadata["heads"].get("other", {}).get("root") == ids["base"].hex(),
                "metadataChanged": before.get("metadata.json") != after.get("metadata.json"),
                "sharedUnchanged": before.get("pieces-" + shared_digest) == after.get("pieces-" + shared_digest),
                "puts": sum("_put_" in request for request in requests),
                "metadataPuts": sum(request.startswith("meta_put_") for request in requests),
                "piecePutBytes": body_counts["piece_put"], "pieceGetBytes": body_counts["piece_get"],
                "manifestPutBytes": body_counts["manifest_put"], "manifestGetBytes": body_counts["manifest_get"],
                "oldManifestGetBytes": store.manifest_reads.get(f"{PREFIX}/manifests/{old_manifest.digest}", 0),
                "heads": requests.count("head"), "preflightHeads": preflight_heads, "preflightDuplicates": preflight_duplicates,
                "oldFrames": old_manifest.count, "newFrames": manifest.count,
                "nestedStatus": nested_status, "lookupStatus": lookup_status, "lookupPayload": lookup_payload,
                "tracking": tracking, "nativeUnchanged": native_unchanged}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-incremental-s3-") as tmp:
        directory = Path(tmp)
        rows = []
        for mode in MODES:
            work = directory / mode
            work.mkdir()
            rows.append(observe(mode, work))
        observations = [{"attempts": rows}]
        if args.evidence is not None:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        check_verdicts([[{"op": mode, "args": []} for mode in MODES]], observations, verdicts)
    print("incremental S3 preflight, payload accounting and CAS accepted by Quint")


if __name__ == "__main__":
    main()
