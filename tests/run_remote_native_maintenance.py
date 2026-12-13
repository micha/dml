"""Observe native remote recovery/maintenance; independent Quint rules decide."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import core
from daggerml import _atomic_sync as batch, _incremental_sync as sync
from daggerml._sync_files import Files, SyncError, encoded
from daggerml._incremental_files import CanonicalManifest, Manifest, native_manifest
from run_cli_workflow import seed, repo, transaction, DEFAULT_MAP_SIZE
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def staged(path):
    sidecar = path / ".dml-incremental-sync-v1"
    return sorted((str(p.relative_to(sidecar)), hashlib.sha256(p.read_bytes()).hexdigest())
                  for p in sidecar.rglob("*") if p.is_file()) if sidecar.exists() else []


class Observer:
    def __init__(self, args):
        self.args, self.rows = args, []

    def inventory(self, path):
        rows = subprocess.run([str(self.args.scanner), str(path)], check=True, capture_output=True).stdout
        native = [line.split() for line in rows.splitlines()]
        return rows, [(key, value) for key, value in native if bytes.fromhex(key.decode()).startswith(b"refs/")], [
            (key, value) for key, value in native if b"push-receipts/" in bytes.fromhex(key.decode())]

    def observe(self, label, path, call, expected=None):
        before, refs, receipts = self.inventory(path)
        files = staged(path)
        reads, writes = 0, 0
        begin, opened, readonly, close = core.txn_begin, core.repo_open, core.repo_open_readonly, core.repo_close
        handles = {}
        def opening(function, source, *args):
            handle = function(source, *args)
            handles[id(handle)] = Path(source).resolve() == path.resolve()
            return handle
        def closing(handle):
            handles.pop(id(handle), None)
            return close(handle)
        def transaction_begin(handle, mode):
            nonlocal reads, writes
            if handles.get(id(handle)):
                reads += mode == core.TXN_READ
                writes += mode == core.TXN_WRITE
            return begin(handle, mode)
        value, status = {}, ""
        with patch.object(core, "repo_open", lambda source, *args: opening(opened, source, *args)), \
             patch.object(core, "repo_open_readonly", lambda source: opening(readonly, source)), \
             patch.object(core, "repo_close", closing), patch.object(core, "txn_begin", transaction_begin):
            try:
                value = call()
            except (core.Error, SyncError) as error:
                status = error.args[0] if isinstance(error, core.Error) else error.status
            except OSError:
                status = "storage_error"
        after, refs_after, receipts_after = self.inventory(path)
        result = value if isinstance(value, dict) else {}
        report = result.get("report", {})
        row = {"label": label, "status": status, "nativeSame": before == after,
               "refsSame": refs == refs_after, "receiptsSame": receipts == receipts_after,
               "stagingSame": files == staged(path), "reads": reads, "writes": writes,
               "exact": expected is None or value == expected, "clean": result.get("clean", False),
               "removed": result.get("removed", -1), "pieces": result.get("pieces", {}).get("count", -1),
               "manifests": result.get("manifests", {}).get("count", -1),
               "removedFiles": result.get("removed_files", -1),
               "unreachable": report.get("intact_unreachable_objects", -1)}
        self.rows.append(row)
        return value


def clear(endpoint):
    inspected = endpoint.staging_inspect()
    endpoint.staging_cleanup(inspected["token"], True)


def update(path, name, root):
    with transaction(path, True) as txn:
        core.txn_ref_update(txn, name.encode(), root)


class WireSource:
    """Exercise shared recovery negotiation against real native storage, no IO mock."""
    def __init__(self, endpoint, features=None):
        self.endpoint = endpoint
        self.features = endpoint.features if features is None else features
        self.batch_max = 256

    def __getattr__(self, name):
        return getattr(self.endpoint, name)


def drive_recovery(remote, intent):
    """Observe native recovery decisions, stopping before receiving work.

    The in-process wire fixture has no child or saved receiving state. Each
    action performs real endpoint IO; Quint still owns the recovery verdicts.
    """
    with TemporaryDirectory(prefix="native-recovery-caller-") as temporary:
        files = Files(Path(temporary).resolve(strict=True))
        handle = core.sync_driver_open(encoded(intent), files.directory,
            destination_identity=intent["local"]["repository_identity"].encode("ascii"))
        try:
            for _ in range(100):
                action = native_manifest(core.sync_driver_next, handle)
                event, values = "complete", {}
                if action["kind"] == "negotiate":
                    caps = remote.capabilities()
                    caps["features"] = list(dict.fromkeys((*sync.BASE_FEATURES, *remote.features)))
                    event, values = "capabilities", {"bytes": encoded(caps)}
                elif action["kind"] == "probe":
                    rows = [(digest.hex(), size) for _, _, digest, size in action["rows"]]
                    flags = ([remote.has("manifests", digest, size or None) for digest, size in rows]
                             if action["object"] == "manifests" else remote.has_batch("pieces", rows))
                    event, values = "available", {"available": tuple(flags)}
                elif action["kind"] == "get_manifest":
                    sync._manifest_from_remote(remote, action["rows"][0][2].hex(), files)
                elif action["kind"] == "recover":
                    sync.recover_remote_fetch(remote, intent)
                elif action["kind"] == "materialize":
                    return
                else:
                    raise RuntimeError("unexpected recovery action " + action["kind"])
                native_manifest(core.sync_driver_event, handle, action["sequence"], event, **values)
            raise RuntimeError("native recovery did not finish")
        finally:
            core.sync_driver_close(handle)


def workflow(o, work):
    source = work / "source"
    ids, _ = seed(source)
    endpoint = sync.LocalEndpoint(source, DEFAULT_MAP_SIZE)
    base = endpoint.select("base", ids["base"].hex())
    side = endpoint.select("side", ids["side"].hex())
    with transaction(source, True) as txn:
        core.txn_tag_create(txn, b"release", ids["side"])
    tag = endpoint.select_tag("release", ids["side"].hex())
    for name in ("base", "side", "next"):
        endpoint.delete_head(name, ids[name].hex())
    def recovery(pointer, kind="head", name="review"):
        return lambda: endpoint.recover_select(kind, name, pointer["root"], pointer["stream_sha256"], pointer["manifest_sha256"])
    clear(endpoint)
    # base is the SECOND parent of merge, and its original named head is gone.
    o.observe("second-parent", source, recovery(base), base)
    clear(endpoint)
    update(source, "merge", ids["next"])
    o.observe("advanced-head", source, recovery(base), base)
    clear(endpoint)
    endpoint.delete_head("merge", ids["next"].hex())
    o.observe("tag-only", source, recovery(tag, "tag", "release"), tag)
    clear(endpoint)
    o.observe("deleted-root", source, recovery(base))
    with transaction(source, True) as txn:
        core.txn_ref_create(txn, b"review", ids["side"])
    o.observe("force-away", source, recovery(base))
    # The root is physically present, even when unrelated tracking/index refs pin
    # it. Those namespaces are NOT wire recovery authority.
    with transaction(source, True) as txn:
        core.txn_ref_create(txn, b"temporary", ids["base"])
    selected = endpoint.select("temporary", ids["base"].hex())
    stream = work / "base.dmll"
    Manifest(endpoint.files.path("manifests", selected["manifest_sha256"])).assemble(endpoint.files, stream)
    with repo(source) as handle:
        core.repo_import_file_tracking(handle, stream, work / "tracking-index", b"origin", b"old", None)
    endpoint.delete_head("temporary", ids["base"].hex())
    clear(endpoint)
    o.observe("tracking-not-authority", source, recovery(base))
    # All batch roots must be live together; one allowed root cannot launder the
    # unreachable sibling. Root equality is not a valid test of this condition.
    updates = [{"kind": "head", "name": "a", "op": "put", "expected": None, "target": ids["base"].hex()},
               {"kind": "tag", "name": "b", "op": "put", "expected": None, "target": ids["side"].hex()}]
    saved = batch.capture_batch(source, updates, Files(work / "batch"), DEFAULT_MAP_SIZE)
    recover_batch = lambda: endpoint.recover_select(None, None, None, saved["stream_sha256"], saved["manifest_sha256"], updates)
    o.observe("one-batch-root-unreachable", source, recover_batch)
    with transaction(source, True) as txn:
        core.txn_ref_create(txn, b"live", ids["merge"])
    o.observe("all-batch-roots", source, recover_batch, saved)
    clear(endpoint)
    from operation_fixtures import scalar, batch as batch_operation
    batch_intent = batch_operation("fetch", {"backend": "ssh", "host": "fixture"}, updates, saved,
                                   repository=work / "local", label="origin")
    o.observe("batch-helper-recovery", source, lambda: drive_recovery(WireSource(endpoint), batch_intent))
    clear(endpoint)
    o.observe("bad-stream", source, lambda: endpoint.recover_select("head", "review", base["root"], "0" * 64, base["manifest_sha256"]))
    clear(endpoint)
    o.observe("bad-manifest", source, lambda: endpoint.recover_select("head", "review", base["root"], base["stream_sha256"], "0" * 64))
    clear(endpoint)
    intent = scalar("fetch", {"backend": "ssh", "host": "fixture"}, "head", "review", None, base,
                    repository=work / "local", label="origin")
    o.observe("missing-recovery-capability", source, lambda: drive_recovery(WireSource(endpoint, ()), intent))
    o.observe("helper-recovery", source, lambda: drive_recovery(WireSource(endpoint), intent))
    o.observe("helper-complete", source, lambda: drive_recovery(WireSource(endpoint), intent))
    manifest = Manifest(endpoint.files.path("manifests", base["manifest_sha256"]))
    piece, _ = next(manifest.rows())
    endpoint.files.path("pieces", piece).unlink()
    o.observe("helper-missing-piece", source, lambda: drive_recovery(WireSource(endpoint), intent))
    endpoint.files.path("pieces", piece).write_bytes(b"corrupt completed staging")
    o.observe("corrupt-not-repaired", source, lambda: drive_recovery(WireSource(endpoint), intent))
    endpoint.files.path("pieces", piece).unlink()
    # A real writer moves the live head AFTER the caller opens its read snapshot,
    # but BEFORE native authorization/export. Both must use that original
    # snapshot (source reads==1), where base is still live-reachable. Hook only
    # the host/native boundary: Python no longer enumerates recovery ancestry.
    clear(endpoint)
    original = core.manifest_capture
    moved = False
    def racing(txn, *args):
        nonlocal moved
        if not moved:
            moved = True
            subprocess.run([sys.executable, "-B", "-c",
                "from daggerml import core; import sys; "
                "r=core.repo_open(sys.argv[1],False,67108864); "
                "t=core.txn_begin(r,core.TXN_WRITE); "
                "core.txn_ref_update(t,b'live',bytes.fromhex(sys.argv[2])); "
                "core.txn_commit(t); core.txn_abort(t); core.repo_close(r)",
                str(source), ids["side"].hex()], check=True)
        return original(txn, *args)
    def race():
        with patch.object(core, "manifest_capture", racing):
            return recovery(base)()
    o.observe("same-snapshot-race", source, race, base)
    # The race itself changes a ref; subsequent collection must recompute roots,
    # not reuse an inspection's reachability. Tracking still pins base here.
    o.observe("gc-inspect", source, endpoint.gc_inspect)
    with transaction(source, True) as txn:
        core.txn_tracking_ref_delete_expected(txn, b"origin", b"old", ids["base"])
    o.observe("gc-live", source, endpoint.gc_collect)
    o.observe("gc-after", source, endpoint.gc_inspect)
    # Batch receipt identity survives GC but is NOT a native retention root.
    receipt = work / "receipt"
    with repo(receipt, True) as handle:
        union = CanonicalManifest(Path(work / "batch/manifests") / saved["manifest_sha256"])
        union.assemble(Files(work / "batch"), work / "batch.dmll")
        core.repo_apply_batch_file_receipt(handle, work / "batch.dmll", work / "receipt-index", updates, b"retained", 1, 0)
    maintenance = sync.LocalEndpoint(receipt, DEFAULT_MAP_SIZE)
    maintenance.select_batch(updates)
    o.observe("batch-staging-inspect", receipt, maintenance.staging_inspect)
    inspected = maintenance.staging_inspect()
    o.observe("batch-cleanup-not-quiescent", receipt, lambda: maintenance.staging_cleanup(inspected["token"], False))
    o.observe("batch-cleanup-stale", receipt, lambda: maintenance.staging_cleanup("0" * 64, True))
    o.observe("batch-staging-cleanup", receipt, lambda: maintenance.staging_cleanup(inspected["token"], True))
    maintenance.select_batch(updates)
    inspected = maintenance.staging_inspect()
    from admin_fault_adapter import partial_cleanup
    def partial():
        with partial_cleanup():
            return maintenance.staging_cleanup(inspected["token"], True)
    o.observe("batch-partial-cleanup", receipt, partial)
    o.observe("batch-old-token-retry", receipt, lambda: maintenance.staging_cleanup(inspected["token"], True))
    refreshed = maintenance.staging_inspect()
    o.observe("batch-reinspected-cleanup", receipt, lambda: maintenance.staging_cleanup(refreshed["token"], True))
    maintenance.delete_head("a", ids["base"].hex())
    maintenance.delete_tag("b", ids["side"].hex())
    o.observe("receipt-gc-inspect", receipt, maintenance.gc_inspect)
    o.observe("receipt-gc", receipt, maintenance.gc_collect)
    o.observe("receipt-after", receipt, maintenance.gc_inspect)
    # Integrity damage blocks collection, including unrelated unreachable damage.
    damaged = work / "damaged"
    damaged.mkdir()
    subprocess.run([str(o.args.scanner), "--seed-remote-inspection", str(damaged)], check=True)
    bad = sync.LocalEndpoint(damaged, DEFAULT_MAP_SIZE)
    o.observe("damage-inspect", damaged, bad.gc_inspect)
    o.observe("damage-collection", damaged, bad.gc_collect)
    # Explicit borrowed handles never reopen or close their owner. An unborrowed
    # maintenance endpoint cannot reopen a live porcelain Repository.
    from daggerml._porcelain import Repository
    with Repository(receipt) as owner:
        o.observe("open-handle-rejected", receipt, maintenance.gc_inspect)
        borrowed = sync.LocalEndpoint(receipt, DEFAULT_MAP_SIZE, repo_handle=owner._handle)
        o.observe("borrowed-inspection", receipt, borrowed.gc_inspect)
        o.observe("borrowed-collection", receipt, borrowed.gc_collect)
        with owner._transaction() as txn:
            core.txn_stats(txn)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner, args.rules = args.scanner.absolute(), args.rules.absolute()
    with TemporaryDirectory(prefix="dml-m4-native-") as temporary:
        observer = Observer(args)
        work = Path(temporary).resolve()
        try:
            workflow(observer, work)
        finally:
            observations = [{"attempts": observer.rows}]
            if args.evidence:
                args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules, work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observer.rows]], observations, verdicts)
    print(f"M4 native recovery/maintenance: {len(observer.rows)} observations accepted by Quint")


if __name__ == "__main__":
    main()
