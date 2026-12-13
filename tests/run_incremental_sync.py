"""Observe incremental application workflows; Quint owns behavioral verdicts."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core, remotes
from daggerml._sync_files import MAP_SIZE
from sync_test_helpers import repo, seed
from native_stream_helpers import import_expected
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def run(directory, scanner):
    source, remote, local = (directory / role for role in ("source", "remote", "local"))
    state, next_state, fetched, fetched_next = (directory / role for role in ("push", "next", "fetch", "fetch-next"))
    ids, base = seed(source)
    with repo(source) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            _, tree, _ = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, ids["next"]))
            ids["next2"] = core.txn_put_object(txn, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, ids["next"]))
            core.txn_ref_create(txn, b"next2", ids["next2"])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    aliases = {value.hex(): name for name, value in ids.items()}
    for path in (remote, local):
        with repo(path, True) as handle:
            import_expected(handle, base, b"main", None)
            txn = core.txn_begin(handle, core.TXN_WRITE)
            try:
                core.txn_ref_create(txn, b"other", ids["base"])
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    for path in (source, local):
        with repo(path) as handle:
            remotes.add_remote(handle, b"upstream", b"filesystem", {"repository": str(remote)})

    def ref(path, name, tracking=False):
        with repo(path) as handle:
            txn = core.txn_begin(handle, core.TXN_READ)
            try:
                try:
                    result = (core.txn_tracking_ref_get(txn, b"upstream", name.encode()) if tracking else
                              core.txn_ref_get(txn, name.encode())).hex()
                    return aliases.get(result, result)
                except core.Error as error:
                    return error.args[0]
            finally:
                core.txn_abort(txn)

    def inventory():
        return tuple(subprocess.run([scanner, path], check=True, capture_output=True).stdout for path in (remote, local))

    rows = []
    driver = Path(__file__).with_name("incremental_consumer.py")
    def observe(label, command):
        report = directory / (label + ".json")
        before = inventory()
        child = subprocess.run([sys.executable, "-B", str(driver), "--map-size", str(MAP_SIZE), *map(str, command)],
                               capture_output=True, text=True, encoding="utf-8", timeout=90,
                               env={**os.environ, "DML_INCREMENTAL_OBSERVATIONS": str(report)})
        transfers = json.loads(report.read_bytes())["transfers"]
        output = child.stdout.strip()
        for identifier, name in aliases.items():
            output = output.replace(identifier, name)
        status = child.stderr.strip().split(": ")[-1] if child.stderr.strip() else ""
        pieces = lambda saved: len(list((saved / "data" / "pieces").glob("[0-9a-f]" * 64)))
        rows.append({"label": label, "code": child.returncode, "output": output.replace("\n", "|"),
                     "status": status, "changed": before != inventory(),
                     "remoteMain": ref(remote, "main"), "remoteOther": ref(remote, "other"),
                     "review": ref(remote, "review"), "nextReview": ref(remote, "next-review"),
                     "localMain": ref(local, "main"), "tracking": ref(local, "review", True),
                     "nextTracking": ref(local, "next-review", True),
                     "sentPieces": sum(t["op"] == "put" and t["kind"] == "pieces" for t in transfers),
                     "receivedPieces": sum(t["op"] == "get" and t["kind"] == "pieces" for t in transfers),
                     "sentBytes": sum(t["bytes"] for t in transfers if t["op"] == "put" and t["kind"] == "pieces"),
                     "receivedBytes": sum(t["bytes"] for t in transfers if t["op"] == "get" and t["kind"] == "pieces"),
                     "fetchPieces": pieces(fetched), "nextFetchPieces": pieces(fetched_next)})

    def prepare(label, source_path, root, saved, name, expected, operation):
        observe(label, ["-R", source_path, "prepare", "upstream", name, "--source-id", ids[root].hex(),
                        "--state", saved, "--expected", expected, "--operation-id", operation])

    def fetch(label, root, saved, name):
        observe(label, ["-R", local, "fetch", "upstream", name, "--source-id", ids[root].hex(),
                        "--expected", "absent", "--state", saved])

    prepare("prepare", source, "merge", state, "review", "absent", "operation-1")
    observe("paused", ["--piece-budget", "2", "push", "--state", state])
    source.rename(directory / "retired-source")
    observe("resumed", ["resume", state])
    # Destroy only fixture-owned incremental cache: all shared availability in
    # the next operation must come from actual native receiver records.
    shutil.rmtree(remote / ".dml-incremental-sync-v1")
    prepare("next-prepare", directory / "retired-source", "next2", next_state,
            "next-review", "absent", "operation-2")
    observe("next-paused", ["--piece-budget", "1", "push", "--state", next_state])
    observe("next-resumed", ["resume", next_state])
    fetch("fetch", "merge", fetched, "review")
    shutil.rmtree(fetched / "data")
    fetch("next-fetch", "next2", fetched_next, "next-review")
    same = directory / "same"
    prepare("same-prepare", directory / "retired-source", "merge", same,
            "review", ids["merge"].hex(), "same")
    observe("same-tip", ["push", "--state", same])
    stale = directory / "stale"
    prepare("stale-prepare", directory / "retired-source", "merge", stale,
            "review", "absent", "stale")
    observe("stale-push", ["push", "--state", stale])
    # Offline inspect/apply via a separate process, with no endpoint instance.
    def offline(label, args):
        before = inventory()
        child = subprocess.run([sys.executable, "-B", "-m", "daggerml", "--json", "-R", str(local),
                                *map(str, args)], capture_output=True, text=True, timeout=60)
        output = child.stdout.strip()
        if child.returncode == 0:
            data = json.loads(output)
            output = ("|".join([f"tracking {data['id']}", f"head {ref(local, 'main')}",
                               *(f"parent {parent}" for parent in data["parents"])])
                      if label == "inspect" else data["id"])
        for identifier, name in aliases.items():
            output = output.replace(identifier, name)
        rows.append({**rows[-1], "label": label, "code": child.returncode, "output": output.replace("\n", "|"),
                     "status": child.stderr.strip().split(": ")[-1] if child.stderr.strip() else "",
                     "changed": before != inventory(), "localMain": ref(local, "main"),
                     "sentPieces": 0, "receivedPieces": 0, "sentBytes": 0, "receivedBytes": 0})
    offline("inspect", ["inspect", "tracking", "upstream", "review"])
    offline("apply", ["apply", "upstream", "review", "main", "--inspected", ids["merge"].hex(),
                      "--expected", ids["base"].hex()])
    with repo(remote) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            core.txn_ref_update(txn, b"review", ids["base"])
            core.txn_ref_delete_expected(txn, b"next-review", ids["next2"])
            core.txn_collect_garbage(txn)
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    shutil.rmtree(state / "data")
    shutil.rmtree(remote / ".dml-incremental-sync-v1")
    shutil.rmtree(directory / "retired-source")
    observe("historical-lookup", ["lookup", state])
    observe("historical-retry", ["resume", state])
    intent = json.loads((state / "intent.json").read_bytes())
    intent["updates"][0]["name"] = "changed"
    (state / "intent.json").write_text(json.dumps(intent, sort_keys=True, separators=(",", ":"),
                                                 ensure_ascii=True, allow_nan=False))
    observe("changed-intent", ["resume", state])
    return {"attempts": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-incremental-replay-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        observations = [run(directory, args.scanner.absolute())]
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        histories = [[{"op": row["label"], "args": []} for row in observations[0]["attempts"]]]
        check_verdicts(histories, observations, verdicts)
    print("new-process incremental filesystem workflow accepted by Quint")


if __name__ == "__main__":
    main()
