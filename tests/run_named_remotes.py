"""Observe installed named-remote helper workflows; Quint owns all verdicts."""

import argparse
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from daggerml import core, remotes
from daggerml._sync_files import SyncError
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

MODES = (
    "filesystem", "ssh", "s3", "plugin", "duplicate", "nested_duplicate", "nonobject", "unknown",
    "runtime", "credential", "nested_credential", "oversize", "backend", "nonfinite", "relative",
    "nul", "surrogate", "tracking_argument", "tracking_duplicate", "noncanonical",
    "remove_active", "remove_partial", "remove_stale", "remove_mismatch", "fetch_race",
    "retarget_partial", "retarget_mismatch", "retarget", "remove", "exports", "gc",
)
ONE = {"host": "one"}
TWO = {"host": "two"}


def status(call):
    try:
        call()
        return "ok"
    except core.Error as error:
        return error.args[0]
    except SyncError as error:
        return error.status


def transact(repo, mode, call):
    txn = core.txn_begin(repo, mode)
    try:
        result = call(txn)
        if mode == core.TXN_WRITE:
            core.txn_commit(txn)
        return result
    finally:
        core.txn_abort(txn)


def snapshot(repo, normalize=lambda data: data):
    return transact(repo, core.TXN_READ, lambda txn: (
        [part for name, backend, target in core.txn_remote_list(txn)
         for part in (name.hex(), backend.hex(), normalize(target).hex())],
        [part.hex() for row in core.txn_tracking_ref_list(txn) for part in row],
    ))


def seed(repo):
    def put(txn):
        tree = core.txn_put_object(txn, core.REC_TREE, core.object_encode(core.REC_TREE))
        a = core.txn_put_object(txn, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree))
        b = core.txn_put_object(txn, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, a))
        return a, b
    return transact(repo, core.TXN_WRITE, put)


def observe(mode, directory):
    repo = core.repo_open(directory / "repo", True)
    result = {"op": mode, "args": [], "status": "", "rows": [], "tracking": [], "payload": "", "helperBackend": "",
              "beforeRows": [], "beforeTracking": [], "beforeExport": [], "afterExport": [],
              "importRows": [], "removed": 0, "refs": 0, "reachable": 0, "unreachable": 0}
    fs_path = str((directory / "peer").resolve())
    fs_json = json.dumps(fs_path, ensure_ascii=True).encode("ascii")
    normalize = (lambda data: data.replace(fs_json, b'"/a"')) if mode == "filesystem" else (lambda data: data)
    try:
        backend, target = b"ssh", ONE
        invalid = {
            "duplicate": b'{"host":"one","host":"two"}',
            "nested_duplicate": b'{"x":{"a":1,"a":2}}',
            "nonobject": b'[]', "unknown": {"host": "one", "extra": 1},
            "runtime": {"host": "one", "ssh_config": "/tmp/config"},
            "credential": {"host": "one", "credentials": "secret"},
            "nested_credential": {"nested": {"credentials": "secret"}},
            "oversize": {"x": "a" * 4096}, "nonfinite": b'{"x":NaN}',
            "relative": {"repository": "relative"},
            "nul": b'{"repository":' + fs_json[:-1] + b'\\u0000b"}',
            "surrogate": b'{"repository":' + fs_json[:-1] + b'\\ud800"}',
        }
        if mode == "filesystem":
            backend, target = b"filesystem", b'{ "repository" : ' + fs_json + b' }'
        elif mode == "s3":
            backend, target = b"s3", {"region": "us-east-1", "prefix": "scope", "bucket": "example-bucket"}
        elif mode == "plugin":
            backend, target = b"custom", b'{"z":2,"a":"\\u00e9"}'
        elif mode == "backend":
            backend = b"bad/backend"
        elif mode in invalid:
            target = invalid[mode]
            if mode in ("nested_duplicate", "nested_credential", "oversize", "nonfinite"):
                backend = b"custom"
            elif mode in ("relative", "nul", "surrogate"):
                backend = b"filesystem"
        if mode in ("filesystem", "ssh", "s3", "plugin", "backend") or mode in invalid:
            result["status"] = status(lambda: remotes.add_remote(repo, b"origin", backend, target))
            if result["status"] == "ok":
                saved_backend, saved_target = remotes.get_remote(repo, b"origin")
                result["payload"] = normalize(json.dumps(saved_target, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("ascii")).hex()
                result["helperBackend"] = saved_backend.hex()
                # Exercise all copied helper list fields, not only the core snapshot.
                result["importRows"] = [part for name, kind, value in remotes.list_remotes(repo)
                    for part in (name.hex(), kind.hex(), normalize(json.dumps(value, sort_keys=True,
                        separators=(",", ":"), ensure_ascii=True).encode("ascii")).hex())]
        elif mode == "noncanonical":
            transact(repo, core.TXN_WRITE, lambda txn: core.txn_remote_create(txn, b"origin", b"ssh", b'{"host": "one"}'))
            result["status"] = status(lambda: remotes.get_remote(repo, b"origin"))
        else:
            a, b = seed(repo)
            remotes.add_remote(repo, b"origin", b"ssh", ONE)
            if mode not in ("exports", "gc"):
                # Adjacent namespace must neither block origin changes nor be pruned.
                remotes.add_remote(repo, b"origin2", b"ssh", TWO)
                bundle = core.repo_export_commit(repo, a)
                core.repo_import_commit_tracking(repo, bundle, b"origin", b"a", None)
                core.repo_import_commit_tracking(repo, bundle, b"origin", b"z", None)
                core.repo_import_commit_tracking(repo, bundle, b"origin2", b"a", None)
                expected = [(b"a", a), (b"z", a)]
                if mode == "fetch_race":
                    # An independently committed fetch after inspection invalidates its expected tip.
                    core.repo_import_commit_tracking(repo, core.repo_export_commit(repo, b), b"origin", b"z", a)
                result["beforeRows"], result["beforeTracking"] = snapshot(repo)
                if mode in ("remove_active",):
                    expected = []
                elif mode in ("remove_partial", "retarget_partial"):
                    expected = expected[:1]
                elif mode == "remove_stale":
                    expected = [(b"a", a), (b"z", b)]
                elif mode == "tracking_argument":
                    expected = None
                elif mode == "tracking_duplicate":
                    expected = [(b"a", a), (b"a", a)]
                old = TWO if mode in ("remove_mismatch", "retarget_mismatch") else ONE
                if mode.startswith("retarget"):
                    result["status"] = status(lambda: remotes.retarget_remote(
                        repo, b"origin", b"ssh", old, b"ssh", TWO, expected_tracking=expected))
                else:
                    result["status"] = status(lambda: remotes.remove_remote(
                        repo, b"origin", b"ssh", old, expected_tracking=expected))
            elif mode == "gc":
                result["removed"] = transact(repo, core.TXN_WRITE, core.txn_collect_garbage)
                report = transact(repo, core.TXN_READ, core.txn_check_integrity)
                result.update(status="ok", refs=report["refs"], reachable=report["reachable_objects"],
                              unreachable=report["intact_unreachable_objects"])
            else:
                # Definition addition cannot change either transfer profile's bytes.
                remotes.remove_remote(repo, b"origin", b"ssh", ONE)
                before = core.repo_export_commit(repo, b)
                core.repo_export_commit_file(repo, b, directory / "before.dmll", directory / "scratch-before")
                remotes.add_remote(repo, b"origin", b"ssh", ONE)
                after = core.repo_export_commit(repo, b)
                core.repo_export_commit_file(repo, b, directory / "after.dmll", directory / "scratch-after")
                result["beforeExport"] = [hashlib.sha256(before).hexdigest(), hashlib.sha256((directory / "before.dmll").read_bytes()).hexdigest()]
                result["afterExport"] = [hashlib.sha256(after).hexdigest(), hashlib.sha256((directory / "after.dmll").read_bytes()).hexdigest()]
                other = core.repo_open(directory / "other", True)
                try:
                    core.repo_import_commit_staged(other, after, b"main")
                    result["importRows"] = snapshot(other)[0]
                    core.repo_import_file_tracking(other, directory / "after.dmll", directory / "scratch-import", b"plain", b"main", None)
                    result["importRows"] += snapshot(other)[0]
                finally:
                    core.repo_close(other)
                result["status"] = "ok"
        result["rows"], result["tracking"] = snapshot(repo, normalize)
        return result
    finally:
        core.repo_close(repo)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-named-remotes-") as tmp:
        directory = Path(tmp)
        rows = []
        for index, mode in enumerate(MODES):
            # Avoid Windows reserved device names (such as "nul") as directory names.
            work = directory / f"case-{index:02d}"
            work.mkdir()
            rows.append(observe(mode, work))
        observations = [{"attempts": rows}]
        if args.evidence is not None:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": mode, "args": []} for mode in MODES]], observations, verdicts)
    print("named remote canonical targets, transactional pruning, exports and GC accepted by Quint")


if __name__ == "__main__":
    main()
