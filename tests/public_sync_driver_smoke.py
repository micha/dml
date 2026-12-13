"""Public single/batch native-driver workflows over a real repository or SDK CAS.

Run with the installed core interpreter. Transport selection and S3 credentials
come from the caller; no installed package, planner or transport is patched.
Test-only post-ACK hooks exercise real native local rollback separately.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

import daggerml as dml
from daggerml import core, _sync_driver as driver


def ids(value):
    return ({kind: {name: commit.id.hex() for name, commit in values.items()}
             for kind, values in value.items()} if isinstance(value, dict) else value.id.hex())


def completed(state):
    operation = dml.SyncOperation.load(state)
    assert operation._state.info["completed"]
    operation._state.close()


def resume_child(repository, state):
    child = subprocess.run([sys.executable, "-B", __file__, "--resume", str(repository), str(state)],
                           check=True, capture_output=True, text=True, timeout=180)
    return json.loads(child.stdout)


def author(head, value):
    with head.dag("value") as dag:
        dag.commit(value)


def exercise(work, backend, target):
    work.mkdir()
    if backend == "filesystem":
        remote = work / "remote"
        with dml.open(remote, create=True, default_branch=None):
            pass
        descriptor = dml.FilesystemRemote(str(remote))
        replacement = dml.FilesystemRemote(str(work / "replacement"))
        with dml.open(work / "replacement", create=True):
            pass
    else:
        descriptor = dml.S3Remote(**target)
        replacement = dml.S3Remote(**{**target, "prefix": target["prefix"] + "-replacement"})
    rows = []
    source = work / "source"
    with dml.open(source, create=True) as repo:
        repo.remotes["origin"] = descriptor
        origin = repo.remotes["origin"]
        main = repo.refs.heads["main"]
        author(main, "single")
        first = main.id
        state = work / "single-push"
        operation = origin.prepare(main, state=state)
        try:
            operation.resume(piece_budget=0)
        except dml.PausedError:
            assert not operation._state.info["attempted"]
        else:
            raise AssertionError("single push did not pause")
        assert operation.resume().id == first
        completed(state)
        rows.append("single-push-pause-same-process-resume")
        author(main, "batch")
        repo.refs.heads["side"] = main
        repo.refs.tags["release"] = main
        operation = origin.prepare([main, repo.refs.heads["side"], repo.refs.tags["release"]],
                                   state=work / "batch-push")
        try:
            operation.resume(piece_budget=0)
        except dml.PausedError:
            assert not operation._state.info["attempted"]
        else:
            raise AssertionError("batch push did not pause")
        selected = main.id.hex()
    result = resume_child(source, work / "batch-push")
    assert result == {"heads": {"main": selected, "side": selected}, "tags": {"release": selected}}
    completed(work / "batch-push")
    rows.append("batch-push-pause-new-process-resume")
    with dml.open(source) as repo:
        origin = repo.remotes["origin"]
        repo.refs.heads["fork"] = dml.Commit(repo, first)
        author(repo.refs.heads["fork"], "diverged")
        del repo.refs.heads["main"]
        repo.refs.heads["main"] = repo.refs.heads["fork"]
        selected = repo.refs.heads["main"].id.hex()
        assert origin.push(repo.refs.heads["main"], force=True).id.hex() == selected
        rows.append("single-force")
        # Batch force uses the same driver and original tracking leases.
        forced = origin.update(force=[repo.refs.heads["main"], repo.refs.heads["side"]])
        assert forced["heads"]["main"].id.hex() == selected
        rows.append("batch-force")
        side = repo.refs.remotes["origin"].heads["side"].id
        assert origin.update(delete=[origin.refs.heads["side"]], state=work / "delete-only") == {"heads": {}, "tags": {}}
        assert repo.refs.remotes["origin"].heads["side"].id == side
        completed(work / "delete-only")
        rows.append("delete-only-zero-row-ack")
    consumer = work / "consumer"
    with dml.open(consumer, create=True) as repo:
        repo.remotes["origin"] = descriptor
        origin = repo.remotes["origin"]
        try:
            origin.refs.heads["main"].fetch(state=work / "single-fetch", piece_budget=0)
        except dml.PausedError as error:
            assert not error.operation._state.info["attempted"]
            assert error.operation.resume(piece_budget=None).id.hex() == selected
        else:
            raise AssertionError("single fetch did not pause")
        completed(work / "single-fetch")
        rows.append("single-fetch-pause-same-process-resume")
        origin.pull(repo.refs.heads["main"])
        assert repo.refs.heads["main"].id.hex() == selected
        rows.append("pull-native-fetch-then-merge")
    consumer = work / "batch-consumer"
    with dml.open(consumer, create=True) as repo:
        repo.remotes["origin"] = descriptor
        try:
            repo.remotes["origin"].fetch(state=work / "batch-fetch", piece_budget=0)
        except dml.PausedError as error:
            assert not error.operation._state.info["attempted"]
        else:
            raise AssertionError("batch fetch did not pause")
    fetched = resume_child(consumer, work / "batch-fetch")
    assert fetched["heads"] == {"main": selected} and set(fetched["tags"]) == {"release"}
    completed(work / "batch-fetch")
    rows.append("batch-fetch-pause-new-process-resume")
    with dml.open(source) as repo:
        origin = repo.remotes["origin"]
        integrate = driver._integrate_push
        for name in ("a", "b", "c", "d"):
            repo.refs.heads[name] = repo.refs.heads["main"]
        operation = origin.prepare([repo.refs.heads["a"], repo.refs.heads["b"]], state=work / "stale-row")
        rival = repo.refs.heads["b"].id
        def stale(*args):
            assert operation._state.info["acknowledged"]
            with repo._transaction(write=True) as tx:
                core.txn_tracking_ref_advance_expected(tx, b"origin", b"b", rival, None)
            return integrate(*args)
        with patch.object(driver, "_integrate_push", stale):
            try:
                operation.resume()
            except dml.ConflictError:
                pass
            else:
                raise AssertionError("stale final local row accepted")
        assert operation.remote_acknowledged and "a" not in repo.refs.remotes["origin"].heads
        assert set(operation.lookup()["heads"]) == {"a", "b"}
        assert dml.inspect_state(operation.state_path).entries[0].classification == "paused"
        rows.append("post-clean-ack-stale-row-atomic-rollback")
        operation = origin.prepare([repo.refs.heads["c"], repo.refs.heads["d"]], state=work / "replaced-definition")
        def replaced(*args):
            assert operation._state.info["acknowledged"]
            origin.retarget(replacement)
            return integrate(*args)
        with patch.object(driver, "_integrate_push", replaced):
            try:
                operation.resume()
            except dml.ConflictError:
                pass
            else:
                raise AssertionError("replaced local definition accepted")
        assert operation.remote_acknowledged
        assert "c" not in repo.refs.remotes["origin"].heads and "d" not in repo.refs.remotes["origin"].heads
        assert set(operation.lookup()["heads"]) == {"c", "d"}
        assert dml.inspect_state(operation.state_path).entries[0].classification == "paused"
        rows.append("post-clean-ack-replaced-definition-atomic-rollback")
    report = {"backend": backend, "ok": True, "checks": rows}
    (work / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, nargs="?")
    parser.add_argument("--backend", choices=("filesystem", "s3"), default="filesystem")
    parser.add_argument("--target-json", type=json.loads)
    parser.add_argument("--resume", nargs=2)
    args = parser.parse_args()
    if args.resume:
        with dml.open(args.resume[0]) as repo:
            result = dml.SyncOperation.load(args.resume[1], repository=repo).resume()
            print(json.dumps(ids(result)))
    elif args.work is None:
        with TemporaryDirectory(prefix="m23-public-sync-") as temporary:
            print(json.dumps(exercise(Path(temporary).resolve(strict=True) / "workflow", args.backend, args.target_json)))
    else:
        print(json.dumps(exercise(args.work.absolute(), args.backend, args.target_json)))


if __name__ == "__main__":
    main()
