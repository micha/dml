"""Live filesystem/restricted-SSH typed-tag workflows; Quint owns verdicts."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core, remotes, _incremental_sync as app
from daggerml._incremental_files import Manifest, capture
from daggerml._push_receipts import inspection
from daggerml._sync_files import MAP_SIZE, Files
from recorded_call_fixtures import literal, put
from sync_test_helpers import repo, seed
from native_stream_helpers import import_expected
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


@contextmanager
def transaction(path, write=False):
    with repo(path) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE if write else core.TXN_READ)
        try:
            yield txn
            if write:
                core.txn_commit(txn)
        finally:
            core.txn_abort(txn)


def snapshot(path, aliases):
    with transaction(path) as txn:
        norm = lambda value: aliases.get(value.hex(), value.hex())
        refs = lambda getter: [name.decode() + "=" + norm(tip) for name, tip in getter(txn)]
        tracked = lambda getter: [remote.decode() + "/" + name.decode() + "=" + norm(tip)
                                 for remote, name, tip in getter(txn)]
        report = core.txn_check_integrity(txn)
        # Independent scalar-descriptor observation: DMLP v1 starts rows at80.
        receipts = [name.decode() + ":" + ("tag" if value[80] == 1 else "head")
                    for name, value in core.txn_push_receipt_list(txn)]
        return {"heads": refs(core.txn_ref_list), "tags": refs(core.txn_tag_list),
                "trackingHeads": tracked(core.txn_tracking_ref_list),
                "trackingTags": tracked(core.txn_tracking_tag_list), "receipts": receipts,
                "reachable": report["reachable_objects"], "objects": sum(core.txn_stats(txn)[key]
                 for key in ("datums", "nodes", "dags", "trees", "commits")),
                "damage": sum(report[key] for key in ("broken_refs", "invalid_entries", "invalid_objects",
                 "broken_reachable_edges", "broken_unreachable_edges", "broken_unreachable_objects"))}


class Observer:
    def __init__(self, directory, args, source, remote, local, ids):
        self.directory, self.args = directory, args
        self.source, self.remote, self.local = source, remote, local
        self.aliases = {value.hex(): label for label, value in ids.items()}
        self.env = dict(os.environ)
        self.rows = []

    def observe(self, label, command, *, local=False, budget=None, fault=None, state=None, at=None):
        before = [subprocess.run([self.args.scanner, path], check=True, capture_output=True).stdout
                  for path in (self.remote, self.local)]
        report = self.directory / "transfers.json"
        requests = Path(self.env.get("DML_TEST_CLI_SSH_LOG", "") + ".requests")
        prior_requests = len(requests.read_bytes().splitlines()) if requests.is_file() else 0
        env = {**self.env, "DML_TAG_CLI_REPORT": str(report)}
        if fault:
            env["DML_TAG_SSH_FAULT"] = fault
        else:
            env.pop("DML_TAG_SSH_FAULT", None)
        argv = [sys.executable, "-B", str(Path(__file__).with_name("tag_cli_consumer.py")),
                "--json", "--map-size", str(MAP_SIZE), "-R", str(at if at is not None else self.local if local else self.source)]
        if budget:
            argv += ["--piece-budget", str(budget)]
        child = subprocess.run([*argv, *map(str, command)], env=env, capture_output=True,
                               text=True, encoding="utf-8", timeout=90)
        result = child.stdout.strip()
        for identifier, name in self.aliases.items():
            result = result.replace(identifier, name)
        value = {}
        if result:
            value = json.loads(result)
            self.last_output = value
            if isinstance(value, dict):
                result = value.get("id", "unexpected-keys")
            else:
                result = "|".join(item.get("kind", "head") + "/" + item["name"] + "=" + item["id"] for item in value)
        statuses = re.findall(r"\b(?:invalid_[a-z_]+|not_found|unsupported_[a-z_]+|map_full|storage_error|integrity_error|outcome_unknown|paused|protocol_error|transport_error)\b", child.stderr)
        transfers = json.loads(report.read_bytes()) if report.exists() else []
        after = [subprocess.run([self.args.scanner, path], check=True, capture_output=True).stdout
                 for path in (self.remote, self.local)]
        saved = json.loads((state / "intent.json").read_bytes()) if state and (state / "intent.json").exists() else {}
        manifest_roots = 0
        if saved:
            manifest_path = state / "data" / "manifests" / saved["manifest_sha256"]
            if manifest_path.exists():
                manifest_roots = len(Manifest(manifest_path).roots)
        operations = [json.loads(line)["op"] for line in requests.read_bytes().splitlines()[prior_requests:]] if requests.is_file() else []
        row = {"label": label, "code": child.returncode, "status": statuses[0] if statuses else "",
               "output": result, "changed": before != after,
               "remote": snapshot(self.remote, self.aliases), "local": snapshot(self.local, self.aliases),
               "sent": sum(item["op"] == "put" and item["kind"] == "pieces" for item in transfers),
               "received": sum(item["op"] == "get" and item["kind"] == "pieces" for item in transfers),
               "stateExists": bool(state and state.exists()), "manifestRoots": manifest_roots,
               "savedKind": saved["updates"][0].get("kind", "") if saved else "", "operations": operations,
               "stagingAllowed": value.get("cleanup_allowed", False) if isinstance(value, dict) else False,
               "stagingPieces": value.get("pieces", {}).get("count", 0) if isinstance(value, dict) else 0,
               "stagingManifests": value.get("manifests", {}).get("count", 0) if isinstance(value, dict) else 0,
               "removedFiles": value.get("removed_files", 0) if isinstance(value, dict) else 0}
        self.rows.append(row)
        return row


def run(directory, args, backend):
    source, remote, local = (directory / role for role in ("source", "remote", "local"))
    ids, base = seed(source)
    with transaction(source, True) as txn:
        node = literal(txn, core.DATUM_I64, 99)
        dag = put(txn, core.REC_DAG, node)
        tree = put(txn, core.REC_TREE, b"future", dag)
        ids["future"] = put(txn, core.REC_COMMIT, tree, ids["merge"])
        core.txn_ref_create(txn, b"future", ids["future"])
        core.txn_tag_create(txn, b"release", ids["merge"])
    for path in (remote, local):
        with repo(path, True) as handle:
            import_expected(handle, base, b"main", None)
        with transaction(path, True) as txn:
            core.txn_ref_create(txn, b"release", ids["base"])
    with transaction(local, True) as txn:
        core.txn_tag_create(txn, b"release", ids["base"])
    target = {"repository": str(remote)} if backend == "filesystem" else {"host": "tag-fixture"}
    for path in (source, local):
        with repo(path) as handle:
            remotes.add_remote(handle, b"upstream", backend.encode(), target)
    with transaction(local, True) as txn:
        core.txn_tracking_ref_advance_expected(txn, b"upstream", b"release", ids["base"], None)
    observer = Observer(directory, args, source, remote, local, ids)
    if backend == "ssh":
        binaries = directory / "bin"
        binaries.mkdir()
        shutil.copy2(args.ssh_exe, binaries / ("ssh.exe" if os.name == "nt" else "ssh"))
        observer.env.update(PATH=str(binaries) + os.pathsep + os.environ["PATH"],
                            DML_TEST_PYTHON=sys.executable,
                            DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("tag_ssh_fixture.py")),
                            DML_TEST_CLI_SSH_REPO=str(remote), DML_TEST_CLI_SSH_LOG=str(directory / "ssh.jsonl"),
                            DML_TAG_MAP_SIZE=str(MAP_SIZE))
    def push(label, name, root, state, operation, **kwargs):
        return observer.observe(label, ["push", "--ref-kind", "tag", "upstream", name,
               "--source-id", ids[root].hex(), "--expected", "absent", "--operation-id", operation,
               "--state", state], state=state, **kwargs)
    state, fetched = directory / "push", directory / "fetch"
    observer.observe("prepare", ["prepare", "--ref-kind", "tag", "upstream", "release", "--source-id",
                     ids["merge"].hex(), "--expected", "absent", "--operation-id", "release", "--state", state], state=state)
    observer.observe("push-paused", ["push", "--state", state], budget=1, state=state)
    observer.observe("staging-inspect", ["staging", "inspect"], at=remote)
    token = observer.last_output.get("token", "")
    observer.observe("staging-cleanup", ["staging", "cleanup", "--expected", token, "--quiescent"], at=remote)
    source.rename(directory / "retired")
    observer.source = directory / "missing-source"
    observer.observe("push-resume", ["resume", state], state=state)
    observer.observe("saved-kind-override-head", ["push", "--ref-kind", "head", "--state", state], state=state)
    observer.observe("saved-kind-override-tag", ["push", "--ref-kind", "tag", "--state", state], state=state)
    observer.source = directory / "retired"
    push("same-tip-rejected", "release", "merge", directory / "same", "same")
    observer.observe("head-tip", ["tip", "upstream", "release"], local=True)
    observer.observe("tag-tip", ["tip", "--ref-kind", "tag", "upstream", "release"], local=True)
    observer.observe("typed-list", ["ls-remote", "--ref-kind", "all", "upstream"], local=True)
    observer.observe("wrong-source", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id",
                     ids["base"].hex(), "--expected", "absent", "--state", directory / "wrong"], local=True)
    observer.observe("fetch-paused", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id",
                     ids["merge"].hex(), "--expected", "absent", "--state", fetched], local=True, budget=1, state=fetched)
    observer.observe("fetch-resume", ["resume", fetched], local=True, state=fetched)
    observer.observe("stale-fetch", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id",
                     ids["merge"].hex(), "--expected", "absent", "--state", directory / "stale"], local=True)
    # A fresh same-content tag requires no record bodies: actual native inventory
    # supplies all pieces after fixture-owned staging is removed.
    shutil.rmtree(remote / ".dml-incremental-sync-v1")
    push("native-dedup", "copy", "merge", directory / "copy", "copy")
    observer.observe("head-tag-only-tip", ["tip", "upstream", "copy"], local=True)
    observer.observe("head-only-list", ["ls-remote", "upstream"], local=True)
    observer.observe("head-tag-only-fetch", ["fetch", "upstream", "copy", "--source-id", ids["merge"].hex(),
                     "--expected", "absent", "--state", directory / "head-only"], local=True)
    guard_state = directory / "nonabsent"
    observer.observe("nonabsent-tag-guard", ["prepare", "--ref-kind", "tag", "upstream", "release", "--source-id",
                     ids["merge"].hex(), "--expected", ids["base"].hex(), "--operation-id", "nonabsent", "--state", guard_state], state=guard_state)
    wrong_manifest = directory / "wrong-manifest"
    shutil.copytree(state, wrong_manifest)
    other_manifest = capture(observer.source, ids["base"], Files(wrong_manifest / "data"), MAP_SIZE)
    wrong_intent = json.loads((wrong_manifest / "intent.json").read_bytes())
    from operation_fixtures import alter_scalar
    wrong_intent = alter_scalar(wrong_intent, ref="wrong-kind", operation_id="wrong-kind", manifest_sha256=other_manifest.digest)
    for filename in ("intent.json", "seal.json", "binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json"):
        (wrong_manifest / filename).unlink(missing_ok=True)
    app.save_state(wrong_manifest, wrong_intent)
    observer.observe("wrong-root-manifest-rejected", ["resume", wrong_manifest], state=wrong_manifest)
    push("future-push", "moving", "future", directory / "future", "future")
    with transaction(local, True) as txn:
        core.txn_tracking_tag_advance_expected(txn, b"upstream", b"moving", ids["base"], None)
    moving = directory / "moving-fetch"
    observer.observe("concurrent-paused", ["fetch", "--ref-kind", "tag", "upstream", "moving", "--source-id",
                     ids["future"].hex(), "--expected", ids["base"].hex(), "--state", moving], local=True, budget=1, state=moving)
    with transaction(local, True) as txn:
        core.txn_tracking_tag_advance_expected(txn, b"upstream", b"moving", ids["side"], ids["base"])
    observer.observe("concurrent-stale", ["resume", moving], local=True, state=moving)
    corrupt = directory / "corrupt-fetch"
    observer.observe("corrupt-paused", ["fetch", "--ref-kind", "tag", "upstream", "moving", "--source-id",
                     ids["future"].hex(), "--expected", ids["side"].hex(), "--state", corrupt], local=True, budget=1, state=corrupt)
    intent = json.loads((corrupt / "intent.json").read_bytes())
    manifest = Manifest(remote / ".dml-incremental-sync-v1" / "manifests" / intent["manifest_sha256"])
    digest, _ = next(manifest.rows())
    piece = remote / ".dml-incremental-sync-v1" / "pieces" / digest
    original = piece.read_bytes()
    piece.write_bytes(original[:-1])
    observer.observe("corrupt-source", ["resume", corrupt], local=True, state=corrupt)
    piece.write_bytes(original)  # explicit fixture-owned repair, never protocol repair
    # Missing executable negotiation fails before state creation/capture; unlike
    # M3, executable tag preparation now has a narrow read-only handshake.
    with repo(observer.source) as handle:
        remotes.add_remote(handle, b"unsupported", b"no-such-adapter", {})
    unsupported = directory / "unsupported"
    observer.observe("unsupported-backend", ["prepare", "--ref-kind", "tag", "unsupported", "release", "--source-id",
                     ids["merge"].hex(), "--expected", "absent", "--operation-id", "unsupported", "--state", unsupported], state=unsupported)
    if backend == "ssh":
        old = directory / "old-caps"
        observer.observe("old-capabilities", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id",
                         ids["merge"].hex(), "--expected", ids["merge"].hex(), "--state", old], local=True,
                         fault="old-capabilities", state=old)
        unknown = directory / "unknown"
        push("lost-reply", "uncertain", "merge", unknown, "unknown", fault="lost-reply")
        shutil.rmtree(unknown / "data")
        observer.observe("recover-lookup", ["lookup", unknown], state=unknown)
        observer.observe("recover-resume", ["resume", unknown], state=unknown)
    # Invalid saved kind is rejected, not silently downgraded to a head.
    saved = state / "intent.json"
    original_intent = json.loads(saved.read_bytes())
    for label, kind, profile in (("wrong-saved-kind", "head", None),
                                  ("unknown-saved-kind", "unknown", None),
                                  ("mixed-saved-profile", "tag", app.PROFILE),
                                  ("missing-saved-kind", None, None)):
        raw = json.loads(json.dumps(original_intent))
        if kind is None:
            del raw["updates"][0]["kind"]
        else:
            raw["updates"][0]["kind"] = kind
        if profile is not None:
            raw["profile"] = profile
        # Preserve canonical bytes so this isolates the invalid saved kind.
        saved.write_text(json.dumps(raw, sort_keys=True, separators=(",", ":"),
                                    ensure_ascii=True, allow_nan=False), encoding="ascii")
        observer.observe(label, ["resume", state], state=state)
    # Actual tag-only remote roots and tracking-tag-only local roots retain every
    # parent and datum after source removal, head/tag release and explicit GC.
    shutil.rmtree(observer.source)
    for path in (remote, local):
        with transaction(path, True) as txn:
            for name, tip in core.txn_ref_list(txn):
                core.txn_ref_delete_expected(txn, name, tip)
            for remote_name, name, tip in core.txn_tracking_ref_list(txn):
                core.txn_tracking_ref_delete_expected(txn, remote_name, name, tip)
            if path == local:
                for name, tip in core.txn_tag_list(txn):
                    core.txn_tag_delete_expected(txn, name, tip)
            core.txn_collect_garbage(txn)
    observer.observe("tag-only-retention", ["inspect", "commit", ids["side"].hex()], local=True)
    return {"backend": backend, "attempts": observer.rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--ssh-exe", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner, args.ssh_exe = args.scanner.absolute(), args.ssh_exe.absolute()
    with TemporaryDirectory(prefix="dml-tag-transport-") as tmp:
        # Staging administration intentionally rejects symlinked ancestors.
        # macOS temporary roots may use /var -> /private/var; select the owned
        # fixture's ordinary canonical path rather than weakening that guard.
        directory = Path(tmp).resolve()
        observations = []
        for backend in ("filesystem", "ssh"):
            work = directory / backend
            work.mkdir()
            observations.append(run(work, args, backend))
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2), encoding="ascii")
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        histories = [[{"op": row["label"], "args": []} for row in observation["attempts"]]
                     for observation in observations]
        check_verdicts(histories, observations, verdicts)
    print("typed-tag filesystem/restricted-SSH workflows accepted by Quint")


if __name__ == "__main__":
    main()
