"""M4 real executable/native and shared-CAS tag observations; Quint owns verdicts.

All faults and filesystem edits belong to disposable fixtures, never installed
runtime state. Repository mode delegates to the actual native LocalEndpoint.
"""
import argparse
from contextlib import contextmanager
from hashlib import sha256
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
from daggerml._sync_files import Files, MAP_SIZE
from native_stream_helpers import import_expected
from recorded_call_fixtures import literal, put
from run_tag_transport import snapshot, transaction
from sync_test_helpers import repo, seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


@contextmanager
def executable(work, backend, launcher):
    binaries = work / "bin"
    binaries.mkdir()
    target = binaries / ("dml-remote-" + backend + (".exe" if os.name == "nt" else ""))
    shutil.copy2(launcher, target)
    target.chmod(0o755)
    previous = dict(os.environ)
    os.environ.update(PATH=str(binaries) + os.pathsep + os.environ["PATH"],
                      DML_TEST_ADAPTER_PYTHON=sys.executable,
                      DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name(
                          "remote_adapter_native_fixture.py" if backend == "testnative" else "remote_adapter_fixture.py")),
                      DML_M4_ADAPTER_TRACE=str(work / "native-trace.jsonl"))
    try:
        yield
    finally:
        os.environ.clear()
        os.environ.update(previous)


class Observer:
    def __init__(self, work, backend, source, remote, local, ids):
        self.work, self.backend, self.source, self.remote, self.local = work, backend, source, remote, local
        self.aliases = {value.hex(): label for label, value in ids.items()}
        self.rows = []

    def requests(self):
        path = self.work / "native-trace.jsonl" if self.backend == "testnative" else self.remote / "trace.jsonl"
        return [json.loads(line) for line in path.read_bytes().splitlines()] if path.exists() else []

    def remote_state(self):
        if self.backend == "testnative":
            state = snapshot(self.remote, self.aliases)
            return {key: state[key] for key in ("heads", "tags", "receipts")}
        path = self.remote / "objects" / "metadata.json"
        if not path.exists():
            return {"heads": [], "tags": [], "receipts": []}
        value = json.loads(path.read_bytes())
        return {**{kind: [name + "=" + self.aliases.get(pointer, pointer)
                          for name, pointer in sorted(value.get(kind, {}).items())] for kind in ("heads", "tags")},
                "receipts": [name + ":" + receipt["intent"]["updates"][0]["kind"]
                             for name, receipt in sorted(value.get("receipts", {}).items())]}

    def durable(self):
        if self.backend == "testnative":
            return (self.remote / "data.mdb").read_bytes()
        path = self.remote / "objects" / "metadata.json"
        return path.read_bytes() if path.exists() else b""

    def observe(self, label, command, *, state=None, at=None, options=None, budget=None, cache=None):
        before, local_before = self.durable(), (self.local / "data.mdb").read_bytes()
        start = len(self.requests())
        argv = [sys.executable, "-B", "-m", "daggerml", "--json", "--map-size", str(MAP_SIZE),
                "--timeout", "10", "-R", str(at if at is not None else self.source)]
        if budget is not None:
            argv += ["--piece-budget", str(budget)]
        if cache:
            argv += ["--pack-cache", str(cache)]
        for key, value in (options or {}).items():
            argv += ["--runtime-option", key + "=" + json.dumps(value)]
        child = subprocess.run([*argv, *map(str, command)], capture_output=True, text=True,
                               encoding="utf-8", timeout=60)
        statuses = re.findall(r"\b(?:invalid_[a-z_]+|not_found|unsupported_[a-z_]+|map_full|storage_error|integrity_error|outcome_unknown|paused|protocol_error|transport_error|conflict)\b", child.stderr)
        output = child.stdout.strip()
        for identifier, name in self.aliases.items():
            output = output.replace(identifier, name)
        if output:
            value = json.loads(output)
            output = (value.get("id", "unexpected-keys") if isinstance(value, dict) else
                      "|".join(item["kind"] + "/" + item["name"] + "=" + item["id"] for item in value))
        saved = json.loads((state / "intent.json").read_bytes()) if state and (state / "intent.json").exists() else {}
        manifest = state / "data" / "manifests" / saved["manifest_sha256"] if saved.get("manifest_sha256") else None
        requests = self.requests()[start:]
        row = {"label": label, "backend": self.backend, "code": child.returncode, "status": statuses[0] if statuses else "",
               "output": output, "operations": [request["op"] for request in requests],
               "stateExists": bool(state and state.exists()), "cacheExists": bool(cache and cache.exists()),
               "savedKind": saved["updates"][0]["kind"] if saved else "",
               "selectedRoots": (len(saved["roots"]) if self.backend == "testcas" and saved else
                                 len(Manifest(manifest).roots) if manifest and manifest.exists() else 0),
               "remoteChanged": before != self.durable(), "localChanged": local_before != (self.local / "data.mdb").read_bytes(),
               "remote": self.remote_state(), "local": snapshot(self.local, self.aliases),
               "piecePuts": sum(request["op"] == "put" and request.get("kind") == "pieces" or
                                request["op"] == "put_immutable" and request.get("key", "").startswith("packs/") for request in requests)}
        self.rows.append(row)
        return row


def run(work, backend, launcher, *, smoke=False):
    source, remote, local = (work / role for role in ("source", "remote", "local"))
    ids, base = seed(source)
    with transaction(source, True) as txn:
        node = literal(txn, core.DATUM_I64, 99)
        dag = put(txn, core.REC_DAG, node)
        tree = put(txn, core.REC_TREE, b"future", dag)
        ids["future"] = put(txn, core.REC_COMMIT, tree, ids["merge"])
        core.txn_ref_create(txn, b"future", ids["future"])
    for path in (remote, local):
        with repo(path, True) as handle:
            if path == local or backend == "testnative":
                import_expected(handle, base, b"release", None)
    # Native test endpoint is initialized explicitly; negotiation never does so.
    for path in (source, local):
        with repo(path) as handle:
            remotes.add_remote(handle, b"upstream", backend.encode(), {"directory": str(remote)})
    with transaction(local, True) as txn:
        core.txn_tag_create(txn, b"release", ids["base"])
        core.txn_tracking_ref_advance_expected(txn, b"upstream", b"release", ids["base"], None)
    o = Observer(work, backend, source, remote, local, ids)
    with executable(work, backend, launcher):
        def prepare(label, state, kind="tag", root="merge", name="release", operation=None, **extra):
            return o.observe(label, ["prepare", "--ref-kind", kind, "upstream", name, "--source-id", ids[root].hex(),
                         "--expected", "absent", "--operation-id", operation or name, "--state", state], state=state, **extra)
        if backend == "testcas":
            head = work / "initial-head"
            prepare("head-prepare-negotiated", head, kind="head", root="base", operation="initial")
            o.observe("head-push", ["push", "--state", head], state=head)
        else:
            prepare("head-prepare-negotiated", work / "negotiated-head", kind="head", name="offline")
        state = work / "tag"
        prepare("tag-prepare", state)
        o.observe("tag-paused", ["push", "--state", state], budget=0 if backend == "testcas" else 1, state=state)
        source.rename(work / "retired-source")
        o.source = work / "missing-source"
        o.observe("tag-resume-no-source", ["resume", state], state=state)
        o.source = work / "retired-source"
        prepare("same-tip-rejected-prepare", work / "same", operation="same")
        o.observe("same-tip-rejected", ["push", "--state", work / "same"], state=work / "same")
        o.observe("head-tip", ["tip", "upstream", "release"], at=local)
        o.observe("tag-tip", ["tip", "--ref-kind", "tag", "upstream", "release"], at=local)
        o.observe("typed-list", ["ls-remote", "--ref-kind", "all", "upstream"], at=local)
        fetched = work / "fetch"
        o.observe("fetch-paused", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id", ids["merge"].hex(),
                  "--expected", "absent", "--state", fetched], at=local, state=fetched, budget=0 if backend == "testcas" else 1)
        o.observe("fetch-resume", ["resume", fetched], at=local, state=fetched)
        if smoke:
            return {"backend": backend, "attempts": o.rows}
        o.observe("stale-fetch", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id", ids["merge"].hex(),
                  "--expected", "absent", "--state", work / "stale"], at=local, state=work / "stale")
        prepare("dedup-prepare", work / "copy", name="copy")
        o.observe("dedup-push", ["push", "--state", work / "copy"], state=work / "copy")
        moving = work / "moving"
        prepare("concurrent-prepare", moving, root="future", name="moving")
        o.observe("concurrent-push", ["push", "--state", moving], state=moving)
        concurrent = work / "concurrent-fetch"
        o.observe("concurrent-fetch-paused", ["fetch", "--ref-kind", "tag", "upstream", "moving", "--source-id", ids["future"].hex(),
                  "--expected", "absent", "--state", concurrent], at=local, state=concurrent, budget=0 if backend == "testcas" else 1)
        with transaction(local, True) as txn:
            core.txn_tracking_tag_advance_expected(txn, b"upstream", b"moving", ids["side"], None)
        o.observe("concurrent-fetch-stale", ["resume", concurrent], at=local, state=concurrent)
        # A sealed native artifact for another selected root cannot be swapped
        # into a new intent. Repository manifests retain their own root check.
        wrong = work / "wrong-artifact"
        wrong.mkdir()
        intent = json.loads((state / "intent.json").read_bytes())
        from operation_fixtures import alter_scalar
        if backend == "testcas":
            changed = alter_scalar(intent, operation_id="wrong", ref="wrong", root=ids["base"].hex())
            for guard in changed["local"]["tracking_expected"]: guard["name"] = "wrong"
            changed["local"]["repository"] = str(o.source)
            changed["local"]["repository_identity"] = core.operation_path_identity(o.source, True).decode("ascii")
            changed["local"]["owned_directory"] = None
            app.save_state(wrong, changed)
            shutil.copytree(state / "data", wrong / "data", dirs_exist_ok=True)
        else:
            other_manifest = capture(o.source, ids["base"], Files(wrong / "data"), MAP_SIZE)
            app.save_state(wrong, alter_scalar(intent, operation_id="wrong", ref="wrong", manifest_sha256=other_manifest.digest))
        o.observe("wrong-root-artifact-rejected", ["resume", wrong], state=wrong)
        # Same operation ID and root but opposite kind is not historical recovery.
        collision = work / "collision"
        prepare("collision-prepare", collision, kind="head", name="release", operation="release")
        o.observe("kind-collision", ["push", "--state", collision], state=collision)
        # Pre-launch usage errors and pre-capture failed negotiation.
        invalid = work / "invalid"
        o.observe("nonabsent-before-launch", ["prepare", "--ref-kind", "tag", "upstream", "unused", "--source-id", ids["merge"].hex(),
                  "--expected", ids["base"].hex(), "--operation-id", "unused", "--state", invalid], state=invalid)
        o.observe("bad-name-before-launch", ["prepare", "--ref-kind", "tag", "upstream", "../bad", "--source-id", ids["merge"].hex(),
                  "--expected", "absent", "--operation-id", "unused", "--state", invalid], state=invalid)
        for label, field, value in (("bad-source-before-launch", "--source-id", "bad"),
                                     ("bad-operation-before-launch", "--operation-id", "../bad"),
                                     ("bad-kind-before-launch", "--ref-kind", "other")):
            command = ["prepare", "--ref-kind", "tag", "upstream", "unused", "--source-id", ids["merge"].hex(),
                       "--expected", "absent", "--operation-id", "unused", "--state", invalid]
            command[command.index(field) + 1] = value
            o.observe(label, command, state=invalid)
        cache = work / "must-not-create-cache"
        if backend == "testnative":
            prepare("old-capabilities", work / "old", name="old", options={"typed_refs": False})
            o.observe("old-capabilities-fetch", ["fetch", "--ref-kind", "tag", "upstream", "release", "--source-id", ids["merge"].hex(),
                      "--expected", "absent", "--state", work / "old-fetch"], at=local, state=work / "old-fetch", options={"typed_refs": False})
            prepare("malformed-capabilities", work / "malformed", name="malformed", options={"ref_kinds": ["tag", "head"]})
            prepare("failed-close", work / "failed-close", name="failed-close", options={"fault": "close-nonzero"})
        else:
            prepare("failed-close", work / "failed-close", name="failed-close", options={"fault": "close-nonzero"}, cache=cache)
            metadata = remote / "objects" / "metadata.json"
            original = metadata.read_bytes()
            # Canonical bytes isolate the obsolete schema, not JSON spelling.
            metadata.write_bytes(b'{"heads":{},"inventory_scope":"typed-sha256","profile":"dml-incremental-sync-v1","receipts":{},"version":1}')
            prepare("old-layout-prepare", work / "old", name="old", cache=cache)
            o.observe("old-layout", ["resume", work / "old"], state=work / "old", cache=cache)
            metadata.write_bytes(original)  # explicit fixture-owned restore, not protocol repair
        # A paused fetch with all records already local must still verify source.
        corrupt = work / "corrupt-fetch"
        intent = json.loads((fetched / "intent.json").read_bytes())
        corrupt.mkdir()
        if backend == "testcas":
            # Packed mode skips complete local closures. Select the five new
            # future records so body verification is actually required.
            intent = alter_scalar(intent, operation_id="corrupt", ref="moving",
                                  root=ids["future"].hex(), expected=ids["side"].hex())
            intent["local"]["tracking_expected"][0].update(name="moving", expected=ids["side"].hex())
        else:
            intent = alter_scalar(intent, expected=ids["merge"].hex())
            intent["local"]["tracking_expected"][0]["expected"] = ids["merge"].hex()
        intent["local"]["owned_directory"] = None
        app.save_state(corrupt, intent)
        store = remote / (".dml-incremental-sync-v1" if backend == "testnative" else "objects")
        if backend == "testcas":
            planned = json.loads((moving / "data/plan.json").read_bytes())["packs"]
            piece = store / "packs" / planned[0]["sha256"]
        else:
            manifest = Manifest(store / "manifests" / intent["manifest_sha256"])
            digest, _ = next(manifest.rows())
            piece = store / "pieces" / digest
        original = piece.read_bytes()
        piece.write_bytes(original[:-1])
        o.observe("corrupt-selected-source", ["resume", corrupt], state=corrupt, at=local)
        piece.write_bytes(original)
        # Lost committed response, then payload/source-free exact historical recovery.
        unknown = work / "unknown"
        prepare("unknown-prepare", unknown, name="uncertain")
        o.observe("lost-reply", ["push", "--state", unknown], state=unknown, options={"fault": "crash-after-publish"})
        shutil.rmtree(unknown / "data")
        shutil.rmtree(o.source)
        o.source = work / "missing-source"
        o.observe("historical-lookup", ["lookup", unknown], state=unknown)
        o.observe("historical-resume", ["resume", unknown], state=unknown)
        # Native tracking tags are full roots without local heads/tags/head tracking.
        with transaction(local, True) as txn:
            for name, tip in core.txn_ref_list(txn):
                core.txn_ref_delete_expected(txn, name, tip)
            for name, tip in core.txn_tag_list(txn):
                core.txn_tag_delete_expected(txn, name, tip)
            for label, name, tip in core.txn_tracking_ref_list(txn):
                core.txn_tracking_ref_delete_expected(txn, label, name, tip)
            core.txn_collect_garbage(txn)
        o.observe("tracking-tag-only-retention", ["inspect", "commit", ids["side"].hex()], at=local)
    return {"backend": backend, "attempts": o.rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--testnative-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-m4-adapter-tags-") as temporary:
        work = Path(temporary).resolve()
        rows = []
        for backend, launcher in (("testnative", args.testnative_exe), ("testcas", args.testcas_exe)):
            path = work / backend
            path.mkdir()
            rows.append(run(path, backend, launcher.absolute()))
        if args.evidence:
            args.evidence.write_text(json.dumps(rows, indent=2) + "\n", encoding="ascii")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, rows)
        histories = [[{"op": attempt["label"], "args": []} for attempt in row["attempts"]] for row in rows]
        check_verdicts(histories, rows, verdicts)
    print("M4 executable native/CAS typed-tag workflows accepted by Quint (" + str(sum(len(row['attempts']) for row in rows)) + " cases)")


if __name__ == "__main__":
    main()
