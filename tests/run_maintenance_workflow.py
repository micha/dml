"""Observe local maintenance through the public binding/CLI; Quint owns verdicts."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core
from native_stream_helpers import export_commit, import_tracking
from recorded_call_fixtures import literal, put
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

MAP_SIZE = 64 << 20


def seed(path, work):
    handle = core.repo_open(path, True, MAP_SIZE)
    try:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            node = literal(txn, core.DATUM_BYTES, b"r" * (2 << 20))
            dag = put(txn, core.REC_DAG, node)
            tree = put(txn, core.REC_TREE, b"snapshot", dag)
            root = put(txn, core.REC_COMMIT, tree)
            core.txn_ref_create(txn, b"main", root)
            core.txn_put_datum(txn, core.datum_encode(core.DATUM_BYTES, b"x" * (2 << 20)))
            core.txn_remote_create(txn, b"origin", b"filesystem", b'{"repository":"fixture"}')
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
        stream = export_commit(handle, root)
        stream_path = work / "fixture.dmll"
        stream_path.write_bytes(stream)
        core.repo_import_incremental_file_expected_receipt(
            handle, stream_path, work / "scratch", b"main", root, b"first", False, 100, 0)
        import_tracking(handle, stream, b"origin", b"review", None)
    finally:
        core.repo_close(handle)
    sidecar = path / ".dml-incremental-sync-v1"
    sidecar.mkdir()
    (sidecar / "keep").write_bytes(b"external receiver identity and staging")
    return root


def check(path):
    handle = core.repo_open_readonly(path)
    try:
        txn = core.txn_begin(handle, core.TXN_READ)
        try:
            return core.txn_check_integrity(txn)
        finally:
            core.txn_abort(txn)
    finally:
        core.repo_close(handle)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def files(path):
    if path.is_file():
        return [""]
    return sorted(str(item.relative_to(path)).replace(os.sep, "/") for item in path.rglob("*")
                  if item.is_file() and item.name != "lock.mdb") if path.exists() else []


def tree_digest(path):
    return digest(json.dumps([(name, digest((path / name).read_bytes())) for name in files(path)],
                             separators=(",", ":")).encode())


class Observer:
    def __init__(self, work, args):
        self.work, self.args, self.rows = work, args, []
        self.command = [str(args.dml)] if args.dml else [sys.executable, "-B", "-m", "daggerml"]

    def inventory(self, path):
        if not (path / "data.mdb").exists():
            return ""
        result = subprocess.run([self.args.scanner, path], capture_output=True)
        if result.returncode:
            raise ValueError(f"inventory {path}: {result.stderr.decode(errors='replace')}")
        return digest(result.stdout)

    def snapshot(self, source, destination):
        data = source / "data.mdb"
        return {"inventory": self.inventory(source),
                "bytes": digest(data.read_bytes()) if data.exists() else "",
                "sidecar": tree_digest(source / ".dml-incremental-sync-v1"),
                "destination": tree_digest(destination) if destination else ""}

    def observe(self, label, source, *, destination=None, command=None, call=None, json_mode=True, globals=()):
        before = self.snapshot(source, destination)
        error_class, error_types, stdout, stderr = "", [], "", ""
        code, status, result = 0, "", None
        if command is not None:
            argv = [*self.command, "-R", str(source), *map(str, globals)]
            if json_mode:
                argv.append("--json")
            child = subprocess.run([*argv, *map(str, command)], capture_output=True,
                                   text=True, encoding="utf-8", timeout=60)
            code, stdout, stderr = child.returncode, child.stdout, child.stderr
            result = json.loads(stdout) if stdout else None
            found = re.search(r"\b(?:invalid_[a-z_]+|not_found|storage_error|integrity_error|map_full)\b", stderr)
            status = found[0] if found else stderr.strip()
        else:
            try:
                result = call()
            except (core.Error, TypeError, ValueError, OverflowError, RuntimeError) as error:
                code, error_class = 1, type(error).__name__
                error_types = [type(item).__name__ for item in error.args]
                status = error.args[0] if isinstance(error, core.Error) else error_class
        after = self.snapshot(source, destination)
        keys = sorted(result) if type(result) is dict else []
        values = [result[key] for key in keys]
        path_output = result.get("path", "") if type(result) is dict else ""
        row = {"label": label, "code": code, "status": status,
               "resultType": type(result).__name__, "errorClass": error_class, "errorTypes": error_types,
               "stdoutBytes": len(stdout.encode("utf-8")),
               "keys": keys, "types": [type(value).__name__ for value in values],
               "numbers": [value if type(value) is int else -1 for value in values],
               "pathOutput": "DEST" if destination and path_output == str(destination.absolute()) else path_output,
               "canonical": not json_mode or not stdout or stdout == json.dumps(
                   result, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False) + "\n",
               "sourceBefore": before["inventory"], "sourceAfter": after["inventory"],
               "bytesBefore": before["bytes"], "bytesAfter": after["bytes"],
               "sidecarBefore": before["sidecar"], "sidecarAfter": after["sidecar"],
               "destinationBefore": before["destination"], "destinationAfter": after["destination"],
               "cloneInventory": self.inventory(destination) if destination else "",
               "destinationFiles": files(destination) if destination else [],
               "sourceSize": (source / "data.mdb").stat().st_size if (source / "data.mdb").exists() else 0,
               "cloneSize": (destination / "data.mdb").stat().st_size if destination and (destination / "data.mdb").exists() else 0}
        self.rows.append(row)
        return result


def workflow(o):
    source = o.work / "source"
    root = seed(source, o.work)
    o.observe("check-source", source, call=lambda: check(source))
    o.observe("stats-json", source, command=["stats"])
    o.observe("stats-text", source, command=["stats"], json_mode=False)
    o.observe("stats-small-map", source, command=["stats"], globals=["--map-size", "1048576"])
    for label in ("new", "empty"):
        destination = o.work / ("clone-" + label)
        if label == "empty":
            destination.mkdir()
        o.observe("compact-" + label, source, destination=destination, command=["compact", destination],
                  json_mode=label == "new", globals=["--map-size", "1048576"])
    clone = o.work / "clone-new"
    o.observe("stats-clone", clone, command=["stats"])
    o.observe("check-clone", clone, call=lambda: check(clone))
    occupied = o.work / "occupied"
    occupied.mkdir()
    (occupied / "keep").write_bytes(b"unrelated")
    occupied_file = o.work / "occupied-file"
    occupied_file.write_bytes(b"unrelated file")
    for label, destination in (("occupied", occupied), ("file", occupied_file), ("self", source),
                               ("source-alias", source / ".." / "source"),
                               ("sidecar", source / ".dml-incremental-sync-v1"),
                               ("sidecar-child", source / ".dml-incremental-sync-v1" / "new")):
        o.observe("compact-" + label, source, destination=destination, command=["compact", destination])
    o.observe("compact-usage", source, command=["compact"])
    o.observe("stats-usage", source, command=["stats", "extra"])
    missing = o.work / "missing"
    o.observe("missing-stats", missing, command=["stats"])
    o.observe("missing-compact", missing, destination=o.work / "missing-clone",
              command=["compact", o.work / "missing-clone"])
    damaged = o.work / "damaged"
    damaged.mkdir()
    subprocess.run([o.args.scanner, "--seed-remote-inspection", damaged], check=True)
    o.observe("stats-damaged", damaged, command=["stats"])
    o.observe("compact-damaged", damaged, destination=o.work / "damaged-clone",
              command=["compact", o.work / "damaged-clone"])
    binding(o, source)
    o.observe("gc", source, command=["gc"])
    o.observe("stats-collected", source, command=["stats"])
    destination = o.work / "clone-collected"
    o.observe("compact-collected", source, destination=destination, command=["compact", destination])
    o.observe("drop-head", source, command=["ref", "delete", "main", "--expected", root.hex()])
    o.observe("drop-tracking", source, command=["tracking", "delete", "origin", "review", "--expected", root.hex()])
    o.observe("gc-released", source, command=["gc"])
    o.observe("stats-released", source, command=["stats"])
    destination = o.work / "clone-released"
    o.observe("compact-released", source, destination=destination, command=["compact", destination])
    o.observe("check-source-released", source, call=lambda: check(source))
    o.observe("check-clone-released", destination, call=lambda: check(destination))


def binding(o, source):
    handle = o.observe("binding-open-path", source, call=lambda: core.repo_open_readonly(source))
    txn = core.txn_begin(handle, core.TXN_READ)
    saved = o.observe("binding-stats", source, call=lambda: core.txn_stats(txn))
    destination = o.work / "busy-read"
    o.observe("binding-busy-read", source, destination=destination,
              call=lambda: core.repo_compact(handle, destination))
    o.observe("binding-after-busy", source, call=lambda: core.txn_stats(txn))
    with ThreadPoolExecutor(max_workers=1) as worker:
        o.observe("binding-foreign-repo", source, destination=o.work / "foreign",
                  call=lambda: worker.submit(core.repo_compact, handle, o.work / "foreign").result())
        o.observe("binding-foreign-txn", source, call=lambda: worker.submit(core.txn_stats, txn).result())
    core.txn_abort(txn)
    o.observe("binding-closed-txn", source, call=lambda: core.txn_stats(txn))
    o.observe("binding-readonly-write", source, call=lambda: core.txn_begin(handle, core.TXN_WRITE))
    o.observe("binding-wrong-txn", source, call=lambda: core.txn_stats(handle))
    o.observe("binding-wrong-path", source, call=lambda: core.repo_compact(handle, 7))
    o.observe("binding-nul-path", source, destination=o.work / "nul",
              call=lambda: core.repo_compact(handle, str(o.work / "nul") + "\0suffix"))
    core.repo_close(handle)
    o.observe("binding-closed-repo", source, destination=o.work / "closed",
              call=lambda: core.repo_compact(handle, o.work / "closed"))
    o.observe("binding-retained-stats", source, call=lambda: saved)
    o.observe("binding-wrong-repo", source, destination=o.work / "wrong",
              call=lambda: core.repo_compact(None, o.work / "wrong"))
    o.observe("binding-wrong-open", source, call=lambda: core.repo_open_readonly(7))
    o.observe("binding-nul-open", source, call=lambda: core.repo_open_readonly(str(source) + "\0suffix"))
    handle = o.observe("binding-open-bytes", source, call=lambda: core.repo_open_readonly(os.fsencode(source)))
    core.repo_close(handle)
    handle = core.repo_open(source, False, MAP_SIZE)
    try:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            core.txn_put_datum(txn, core.datum_encode(core.DATUM_I64, 99))
            o.observe("binding-uncommitted-stats", source, call=lambda: core.txn_stats(txn))
            destination = o.work / "busy-write"
            o.observe("binding-busy-write", source, destination=destination,
                      call=lambda: core.repo_compact(handle, destination))
        finally:
            core.txn_abort(txn)
        destination = o.work / "binding-clone"
        o.observe("binding-compact", source, destination=destination,
                  call=lambda: core.repo_compact(handle, destination))
    finally:
        core.repo_close(handle)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--dml", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner, args.rules = args.scanner.absolute(), args.rules.absolute()
    args.dml = args.dml.absolute() if args.dml else None
    with TemporaryDirectory(prefix="dml-maintenance-workflow-") as temporary:
        work = Path(temporary).resolve(strict=True)
        observer = Observer(work, args)
        try:
            workflow(observer)
        finally:
            observations = [{"attempts": observer.rows}]
            if args.evidence:
                args.evidence.write_text(json.dumps(observations, indent=2) + "\n", encoding="utf-8")
        verdict_dir = work / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules, verdict_dir, observations)
        histories = [[{"op": "maintenance", "args": [row["label"]]} for row in observer.rows]]
        check_verdicts(histories, observations, verdicts)
    print("Public maintenance binding/CLI workflow passed.")


if __name__ == "__main__":
    main()
