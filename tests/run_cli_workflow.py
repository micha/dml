"""Observe public dml subprocess workflows; Quint, not this runner, owns verdicts.

The optional --dml executable repeats the same histories against an installed
console script. SSH here is a pipe/executable fixture, not authentication.
"""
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

from daggerml import core, remotes
from native_stream_helpers import export_commit, import_expected, import_tracking
from daggerml.cli import DEFAULT_MAP_SIZE
from recorded_call_fixtures import literal, put
from run_histories import (add_quint_arguments, check_verdicts, evaluate,
                           quint_command, read_histories)


@contextmanager
def repo(path, create=False):
    # Match dml's default map size so Windows LMDB does not resize data.mdb on read opens.
    handle = core.repo_open(path, create, DEFAULT_MAP_SIZE)
    try:
        yield handle
    finally:
        core.repo_close(handle)


def seed(source):
    with repo(source, True) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        ids = {}
        try:
            for label, value, parents in (("base", 1, ()), ("side", 2, ()), ("merge", 3, ("side", "base"))):
                node = literal(txn, core.DATUM_I64, value)
                dag = put(txn, core.REC_DAG, node)
                tree = put(txn, core.REC_TREE, b"snapshot", dag)
                ids[label] = put(txn, core.REC_COMMIT, tree, *(ids[parent] for parent in parents))
                core.txn_ref_create(txn, label.encode(), ids[label])
            ids["next"] = put(txn, core.REC_COMMIT, tree, ids["merge"])
            core.txn_ref_create(txn, b"next", ids["next"])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
        base = export_commit(handle, ids["base"])
    return ids, base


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


def native(path):
    if not (path / "data.mdb").exists():
        return {"heads": [], "tracking": [], "remotes": []}
    with transaction(path) as txn:
        return {
            "heads": [f"{name.decode()}={tip.hex()}" for name, tip in core.txn_ref_list(txn)],
            "tracking": [f"{remote.decode()}/{name.decode()}={tip.hex()}"
                         for remote, name, tip in core.txn_tracking_ref_list(txn)],
            "remotes": [f"{name.decode()}={backend.decode()}:{target.decode()}"
                        for name, backend, target in core.txn_remote_list(txn)],
        }


def flat(value, path=""):
    """Lossless JSON tree observations, preserving list order and empty shapes."""
    if isinstance(value, dict):
        return [part for key in sorted(value) for part in flat(value[key], f"{path}.{key}" if path else key)] or [path + "={}"]
    if isinstance(value, list):
        return [part for index, item in enumerate(value) for part in flat(item, f"{path}[{index}]")] or [path + "=[]"]
    return [path + "=" + json.dumps(value, ensure_ascii=True, allow_nan=False)]


class Observer:
    def __init__(self, directory, args):
        self.directory, self.args = directory, args
        self.command = [str(args.dml)] if args.dml else [sys.executable, "-B", "-m", "daggerml"]
        self.aliases = {}
        self.rows = []
        self.env = dict(os.environ)

    def normalize(self, text):
        for identifier, name in self.aliases.items():
            text = text.replace(identifier, name)
        # JSON strings use escaped backslashes on Windows; normalize that spelling too.
        for spelling in (str(self.directory), json.dumps(str(self.directory))[1:-1]):
            text = text.replace(spelling, "$WORK")
        return text.replace("\\\\", "/") if os.name == "nt" else text

    def inventory(self, paths):
        return [subprocess.run([str(self.args.scanner), str(path)], capture_output=True,
                               check=True).stdout if (path / "data.mdb").exists() else b""
                for path in paths]

    def observe(self, label, command, path=None, globals=(), watch=None, json_mode=True,
                cwd=None, extra=(), inspect_native=True, state_watch=None, metadata_watch=None):
        def state_files():
            return {str(file.relative_to(state_watch)): hashlib.sha256(file.read_bytes()).hexdigest()
                    for file in state_watch.rglob("*") if file.is_file()} if state_watch else {}
        saved_before = state_files()
        def metadata_bytes():
            return metadata_watch.read_bytes() if metadata_watch and metadata_watch.exists() else b""
        publication_before = metadata_bytes()
        paths = watch if watch is not None else ([path] if path else [])
        before = self.inventory(paths)
        data_before = [hashlib.sha256((p / "data.mdb").read_bytes()).hexdigest()
                       if (p / "data.mdb").exists() else "" for p in paths]
        argv = [*self.command, *map(str, globals)]
        if path is not None:
            argv += ["-R", str(path)]
        if json_mode:
            argv += ["--json"]
        argv += list(map(str, command))
        child = subprocess.run(argv, cwd=cwd or self.directory, env=self.env, capture_output=True,
                               text=True, encoding="utf-8", timeout=45)
        if self.env.get("DML_TEST_WORKFLOW_TRACE"):
            print(json.dumps({"label": label, "code": child.returncode, "stderr": child.stderr}), file=sys.stderr, flush=True)
        stdout = child.stdout.strip()
        parsed = json.loads(stdout) if stdout and (json_mode or stdout.startswith(("{", "["))) else None
        output = flat(parsed) if parsed is not None else ([stdout] if stdout else [])
        canonical = not json_mode or not stdout or child.stdout == json.dumps(parsed, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False) + "\n"
        status = re.findall(r"\b(?:invalid_[a-z_]+|not_found|unsupported_[a-z_]+|out_of_memory|map_full|storage_error|integrity_error|outcome_unknown|paused|protocol_error|transport_error|write_rejected|conflict|usage)\b", child.stderr)
        after = self.inventory(paths)
        data_after = [hashlib.sha256((p / "data.mdb").read_bytes()).hexdigest()
                      if (p / "data.mdb").exists() else "" for p in paths]
        state = native(path) if path and inspect_native else {"heads": [], "tracking": [], "remotes": []}
        row = {"label": label, "code": child.returncode,
               "status": next((item for item in status if item != "usage"), status[0] if status else ("" if not child.stderr else child.stderr.strip())),
               "output": [self.normalize(item).encode("utf-8").hex() for item in output], "canonical": canonical,
               "changed": before != after, "bytesChanged": data_before != data_after,
               "stateChanged": saved_before != state_files(),
               "publishedChanged": publication_before != metadata_bytes(),
               "heads": [self.normalize(item) for item in state["heads"]],
               "tracking": [self.normalize(item) for item in state["tracking"]],
               "remotes": [self.normalize(item).encode("utf-8").hex() for item in state["remotes"]],
               "extra": [self.normalize(str(item)) for item in (extra() if callable(extra) else extra)]}
        self.rows.append(row)
        return row


def administrative(o):
    work = o.directory / "admin"
    work.mkdir()
    path = work / "repo"
    o.observe("version", ["version"])
    o.observe("init", ["init", path], watch=[path])
    o.observe("schema", ["schema"], path)
    ids, _ = seed(work / "fixture")
    o.aliases.update({value.hex(): name for name, value in ids.items()})
    with repo(work / "fixture") as source, repo(path) as target:
        for name in ("base", "side", "merge", "next"):
            import_expected(target, export_commit(source, ids[name]), name.encode(), None)
        import_tracking(target, export_commit(source, ids["merge"]), b"origin", b"review", None)
    with transaction(path) as txn:
        for name in ("base", "side", "merge"):
            _, tree_id, _ = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, ids[name]))
            view, _, _ = core.object_decode(core.txn_get_object(txn, core.REC_TREE, tree_id))
            dag_id, _ = core.object_view_entry(view, 0)
            _, node_id, _ = core.object_decode(core.txn_get_object(txn, core.REC_DAG, dag_id))
            _, datum_id, _ = core.object_decode(core.txn_get_object(txn, core.REC_NODE, node_id))
            o.aliases.update({value.hex(): name + "-" + kind for kind, value in
                              (("tree", tree_id), ("dag", dag_id), ("node", node_id), ("datum", datum_id))})
    o.observe("heads", ["heads"], path)
    o.observe("ref-get", ["ref", "get", "base"], path)
    o.observe("ref-create", ["ref", "create", "scratch", ids["base"].hex()], path)
    o.observe("ref-duplicate", ["ref", "create", "scratch", ids["base"].hex()], path)
    o.observe("ref-stale", ["ref", "update", "scratch", ids["merge"].hex(), "--expected", ids["side"].hex()], path)
    o.observe("ref-update", ["ref", "update", "scratch", ids["merge"].hex(), "--expected", ids["base"].hex()], path)
    o.observe("ref-delete-stale", ["ref", "delete", "scratch", "--expected", ids["base"].hex()], path)
    o.observe("ref-delete", ["ref", "delete", "scratch", "--expected", ids["merge"].hex()], path)
    o.observe("tracking-list", ["tracking", "list"], path)
    o.observe("tracking-filter", ["tracking", "list", "other"], path)
    o.observe("tracking-get", ["tracking", "get", "origin", "review"], path)
    o.observe("apply-stale", ["apply", "origin", "review", "--inspected", ids["base"].hex(), "applied", "--expected", "absent"], path)
    o.observe("apply", ["apply", "origin", "review", "--inspected", ids["merge"].hex(), "applied", "--expected", "absent"], path)
    o.observe("tracking-delete-stale", ["tracking", "delete", "origin", "review", "--expected", ids["base"].hex()], path)
    o.observe("tracking-delete", ["tracking", "delete", "origin", "review", "--expected", ids["merge"].hex()], path)
    o.observe("log-first", ["log", "merge"], path)
    o.observe("log-all", ["log", "--commit", ids["merge"].hex(), "--all-parents"], path)
    o.observe("log-max", ["log", "merge", "--all-parents", "--max-count", "2"], path)
    o.observe("log-zero", ["log", "--commit", bytes(16).hex(), "--max-count", "0"], path)
    # Literal ID-only reads are immutable even when a named ref later changes.
    with transaction(path) as txn:
        _, tree, _ = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, ids["merge"]))
        tree_view, _, _ = core.object_decode(core.txn_get_object(txn, core.REC_TREE, tree))
        dag, _ = core.object_view_entry(tree_view, 0)
        _, node, _ = core.object_decode(core.txn_get_object(txn, core.REC_DAG, dag))
    o.aliases.update({tree.hex(): "merge-tree", dag.hex(): "merge-dag", node.hex(): "merge-node"})
    for kind, value in (("commit", ids["merge"]), ("tree", tree), ("dag", dag), ("node", node)):
        o.observe("inspect-" + kind, ["inspect", kind, value.hex()], path)
        o.observe("text-" + kind, ["inspect", kind, value.hex()], path, json_mode=False)
    o.observe("inspect-head", ["inspect", "head", "merge"], path)
    o.observe("inspect-wrong-type", ["inspect", "tree", ids["merge"].hex()], path)
    o.observe("missing-head", ["ref", "get", "absent"], path)
    for label, command, globals in (
        ("usage-name", ["ref", "get", "bad/name"], ()),
        ("usage-id", ["ref", "create", "bad", "G" * 32], ()),
        ("usage-guard", ["ref", "delete", "base"], ()),
        ("usage-post-global", ["heads", "--json"], ()),
        ("usage-map", ["schema"], ("--map-size", "0")),
        ("usage-runtime", ["schema"], ("--runtime-option", "x=1", "--runtime-option", "x=2")),
    ):
        o.observe(label, command, path, globals=globals)
    child = path / "child"
    child.mkdir()
    o.observe("no-parent-discovery", ["schema"], cwd=child, watch=[path])
    o.observe("no-implicit-init", ["schema"], work / "missing")
    # Unreachable primitive record: reading/checking must not collect it.
    with transaction(path, True) as txn:
        orphan = core.txn_put_datum(txn, core.datum_encode(core.DATUM_I64, 9999))
    o.aliases[orphan.hex()] = "orphan"
    o.observe("check-unreachable", ["check", "--unreachable"], path)
    o.observe("gc", ["gc"], path)
    o.observe("check-clean", ["check", "--unreachable"], path)
    damaged = work / "damaged"
    damaged.mkdir()
    subprocess.run([str(o.args.scanner), "--seed-ref-inspection", str(damaged)], check=True)
    o.observe("check-damaged", ["check", "--unreachable"], damaged, inspect_native=False)
    o.observe("gc-damaged", ["gc"], damaged, inspect_native=False)
    o.observe("heads-damaged", ["heads"], damaged, inspect_native=False)
    o.observe("tracking-damaged", ["tracking", "list", "origin"], damaged, inspect_native=False)
    o.observe("delete-dangling", ["ref", "delete", "dangling", "--expected", "0" * 32], damaged, inspect_native=False)
    o.observe("delete-dangling-tracking", ["tracking", "delete", "origin", "dangling", "--expected", "0" * 32], damaged, inspect_native=False)
    return path, ids


def datums(o, path):
    values = [("null", core.DATUM_NULL, None), ("bool", core.DATUM_BOOL, True),
              ("i64", core.DATUM_I64, -(1 << 63)), ("f64", core.DATUM_F64, -0.0),
              ("bytes", core.DATUM_BYTES, b"\x00\xff\n"), ("string", core.DATUM_STRING, "e\u0301".encode()),
              ("uri", core.DATUM_URI, b"https://example.com/a?x=1#f")]
    ids = {}
    with transaction(path, True) as txn:
        for name, kind, value in values:
            packed = core.datum_encode(kind, value)
            ids[name] = core.txn_put_datum(txn, packed)
        for name, kind, value in (("list", core.DATUM_LIST, [ids["i64"], ids["null"], ids["i64"]]),
                                  ("set", core.DATUM_SET, [ids["null"], ids["i64"]]),
                                  ("map", core.DATUM_MAP, [(ids["i64"], ids["bool"]), (ids["null"], ids["string"])]),
                                  ("nan", core.DATUM_F64, float("nan")),
                                  ("infinity", core.DATUM_F64, float("inf")),
                                  ("negative-infinity", core.DATUM_F64, float("-inf"))):
            ids[name] = core.txn_put_datum(txn, core.datum_encode(kind, value))
        # Object profiles exercise ordered named bindings and a real subdag node.
        literal = put(txn, core.REC_NODE, ids["null"])
        inner = put(txn, core.REC_DAG, literal, b"value", literal)
        subdag = put(txn, core.REC_NODE, core.NODE_SUBDAG, inner)
        outer = put(txn, core.REC_DAG, subdag, b"input", literal)
    o.aliases.update({value.hex(): "datum-" + name for name, value in ids.items()})
    o.aliases.update({literal.hex(): "literal", inner.hex(): "inner", subdag.hex(): "subdag", outer.hex(): "outer"})
    for name, identifier in ids.items():
        o.observe("datum-" + name, ["inspect", "datum", identifier.hex()], path)
        o.observe("text-datum-" + name, ["inspect", "datum", identifier.hex()], path, json_mode=False)
    for name, kind, identifier in (("literal", "node", literal), ("subdag", "node", subdag),
                                   ("inner", "dag", inner), ("outer", "dag", outer)):
        o.observe("object-" + name, ["inspect", kind, identifier.hex()], path)


def remote_admin(o, path, ids):
    target = '{"host":"one"}'
    other = '{"host":"two"}'
    o.observe("remote-add", ["remote", "add", "saved", "--backend", "ssh", "--target-json", target], path)
    o.observe("remote-list", ["remote", "list"], path)
    o.observe("remote-show", ["remote", "show", "saved"], path)
    o.observe("remote-duplicate", ["remote", "add", "saved", "--backend", "ssh", "--target-json", target], path)
    for label, value in (("duplicate-json", '{"host":"one","host":"two"}'),
                         ("runtime-json", '{"host":"one","timeout":1}'),
                         ("credential-json", '{"host":"one","password":"secret"}'),
                         ("bad-json", '[]')):
        o.observe("remote-" + label, ["remote", "add", "bad", "--backend", "ssh", "--target-json", value], path)
    o.observe("remote-half-guard", ["remote", "remove", "saved", "--expected-backend", "ssh"], path)
    o.observe("remote-cas", ["remote", "remove", "saved", "--expected-backend", "ssh", "--expected-target-json", other], path)
    with repo(path) as handle:
        import_tracking(handle, export_commit(handle, ids["merge"]), b"saved", b"review", None)
        import_tracking(handle, export_commit(handle, ids["base"]), b"saved", b"base", None)
    o.observe("remote-active", ["remote", "remove", "saved"], path)
    o.observe("remote-partial", ["remote", "remove", "saved", "--prune-tracking", "review=" + ids["merge"].hex()], path)
    o.observe("remote-stale", ["remote", "remove", "saved", "--prune-tracking", "review=" + ids["base"].hex(), "--prune-tracking", "base=" + ids["base"].hex()], path)
    o.observe("remote-retarget", ["remote", "retarget", "saved", "--backend", "ssh", "--target-json", other,
                                  "--prune-tracking", "review=" + ids["merge"].hex(), "--prune-tracking", "base=" + ids["base"].hex()], path)
    o.observe("remote-remove", ["remote", "remove", "saved"], path)


def sync_backend(o, backend):
    directory = o.directory / backend
    directory.mkdir()
    source, local, destination = (directory / role for role in ("source", "local", "remote"))
    ids, base = seed(source)
    o.aliases.update({value.hex(): name for name, value in ids.items()})
    with repo(local, True) as handle:
        import_expected(handle, base, b"main", None)
    if backend in ("filesystem", "ssh"):
        with repo(destination, True) as handle:
            import_expected(handle, base, b"main", None)
    targets = {"filesystem": {"repository": str(destination)}, "ssh": {"host": "cli-fixture"},
               "testrepo": {"directory": str(destination)}, "testcas": {"directory": str(destination)}}
    target = json.dumps(targets[backend], separators=(",", ":"))
    for repository in (source, local):
        o.observe(backend + "-remote-" + ("source" if repository == source else "local"), ["remote", "add", "upstream", "--backend", backend, "--target-json", target], repository)
    o.env["DML_TEST_CLI_SSH_REPO"] = str(destination)
    o.env["DML_TEST_CLI_SSH_LOG"] = str(directory / "ssh.jsonl")
    state = directory / "push-state"
    fetch_state = directory / "fetch-state"
    def endpoint_head():
        if backend in ("filesystem", "ssh"):
            return ["published=" + next((row.split("=", 1)[1] for row in native(destination)["heads"] if row.startswith("review=")), "not_found")]
        if backend == "testrepo":
            file = destination / "state.json"
            return ["published=" + (json.loads(file.read_bytes())["heads"].get("review", {}).get("root", "not_found") if file.exists() else "not_found")]
        file = destination / "objects" / "metadata.json"
        return ["published=" + (json.loads(file.read_bytes())["heads"].get("review", "not_found") if file.exists() else "not_found")]
    def observe(name, command, path, **kwargs):
        watch = [path] + ([destination] if backend in ("filesystem", "ssh") and path != destination else [])
        metadata = (destination / "state.json" if backend == "testrepo" else destination / "objects" / "metadata.json") if backend in ("testrepo", "testcas") else None
        return o.observe(backend + "-" + name, command, path, watch=watch, metadata_watch=metadata, **kwargs)
    observe("one-shot", ["push", "upstream", "first", "--source-id", ids["base"].hex(), "--expected", "absent", "--operation-id", "first", "--state", directory / "first-state"], source, extra=endpoint_head)
    observe("prepare", ["prepare", "upstream", "review", "--source-id", ids["merge"].hex(), "--expected", "absent", "--operation-id", "operation", "--state", state], source, extra=endpoint_head)
    observe("paused", ["push", "--state", state], source, globals=("--piece-budget", "0" if backend == "testcas" else "1"), extra=endpoint_head)
    # Source retirement and a missing local -R prove saved state, not live names,
    # selects the target and exact closure when another process resumes.
    retired = directory / "retired"
    source.rename(retired)
    observe("resumed", ["resume", "--state", state], directory / "missing", extra=endpoint_head)
    observe("tip", ["tip", "upstream", "review"], local)
    observe("ls-remote", ["ls-remote", "upstream"], local)
    observe("fetch-paused", ["fetch", "upstream", "review", "--source-id", ids["merge"].hex(), "--expected", "absent", "--state", fetch_state], local, globals=("--piece-budget", "0" if backend == "testcas" else "1"), extra=endpoint_head)
    observe("fetch", ["resume", "--state", fetch_state], local, extra=endpoint_head)
    observe("inspect-tracking", ["inspect", "tracking", "upstream", "review"], local)
    observe("log-tracking", ["log", "--tracking", "upstream", "review", "--max-count", "1"], local)
    # Take endpoint offline before the separate local apply operation.
    offline = directory / "offline"
    destination.rename(offline)
    observe("apply", ["apply", "upstream", "review", "--inspected", ids["merge"].hex(), "main", "--expected", ids["base"].hex()], local)
    offline.rename(destination)
    observe("advance", ["push", "upstream", "review", "--source-id", ids["next"].hex(), "--expected", ids["merge"].hex(), "--operation-id", "advance", "--state", directory / "advance-state"], retired, extra=endpoint_head)
    # Payload-free exact historical lookup does not need source or data files.
    shutil.rmtree(state / "data")
    observe("lookup", ["lookup", "--state", state], directory / "missing", extra=endpoint_head, state_watch=state)
    observe("retry", ["resume", state], directory / "missing", extra=endpoint_head)
    intent = state / "intent.json"
    saved = json.loads(intent.read_bytes())
    from operation_fixtures import alter_scalar
    saved = alter_scalar(saved, root=ids["base"].hex())
    intent.write_text(json.dumps(saved, sort_keys=True, separators=(",", ":"),
                                 ensure_ascii=True, allow_nan=False), encoding="ascii")
    observe("changed-intent", ["resume", "--state", state], directory / "missing", extra=endpoint_head)
    if backend in ("testrepo", "testcas"):
        unknown = directory / "unknown"
        observe("unknown", ["push", "upstream", "uncertain", "--source-id", ids["merge"].hex(), "--expected", "absent", "--operation-id", "unknown", "--state", unknown], retired,
                  globals=("--runtime-option", 'fault="crash-after-publish"', "--runtime-option", 'session_secret="ephemeral"'))
        shutil.rmtree(unknown / "data")
        observe("recover", ["lookup", "--state", unknown], directory / "missing", state_watch=unknown)
        durable = b"".join(file.read_bytes() for file in unknown.glob("*.json"))
        # Report raw durable contents and the independent fixture trace; Quint
        # checks secret absence and fresh runtime options, not this Python code.
        traces = [json.loads(line) for line in (destination / "trace.jsonl").read_bytes().splitlines()]
        observe("durable", ["schema"], local,
                  extra=["secret_present=" + str(b"ephemeral" in durable),
                         "runtime_present=" + str(b"runtime_options" in durable),
                         "secret_sessions=" + str(sum(event.get("runtime_options", {}).get("session_secret") == "ephemeral" for event in traces)),
                         "clean_last_session=" + str([event["runtime_options"] for event in traces if event["op"] == "capabilities"][-1] == {})])


def merge_workflow(o):
    """Observe fixed local-policy and fetch-then-CAS cases, not expected verdicts."""
    work = o.directory / "merge-cli"
    work.mkdir()
    source = work / "fixture"
    ids, _ = seed(source)
    with repo(source) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            trees = {name: core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, ids[name]))[1]
                     for name in ("base", "side", "merge")}
            for name, tree, parents in (
                    ("joined", "base", ("base", "side")),
                    ("clean", "base", ("base",)), ("left", "side", ("base",)),
                    ("right", "merge", ("base",)),
                    ("strict-joined", "merge", ("clean", "right")),
                    ("pulled", "base", ("joined", "next"))):
                ids[name] = put(txn, core.REC_COMMIT, trees[tree], *(ids[parent] for parent in parents))
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
        data = export_commit(handle, ids["next"])
    o.aliases.update({value.hex(): name for name, value in ids.items()})
    rows = []

    def setup(label, main="base", backend=None):
        path = work / label
        with repo(path, True) as handle:
            import_expected(handle, data, b"forward", None)
            txn = core.txn_begin(handle, core.TXN_WRITE)
            try:
                # Independent fixture constructors establish exact content IDs;
                # no command output is used to choose its expected new ID.
                for name, tree, parents in (
                        ("joined", "base", ("base", "side")),
                        ("clean", "base", ("base",)), ("left", "side", ("base",)),
                        ("right", "merge", ("base",)),
                        ("strict-joined", "merge", ("clean", "right")),
                        ("pulled", "base", ("joined", "next"))):
                    put(txn, core.REC_COMMIT, trees[tree], *(ids[parent] for parent in parents))
                core.txn_ref_create(txn, b"main", ids[main])
                core.txn_ref_create(txn, b"source", ids["side"])
                core.txn_tag_create(txn, b"release", ids["next"])
                core.txn_tracking_ref_advance_expected(txn, b"observed", b"review", ids["next"], None)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)
            if backend:
                destination = o.directory / backend / "remote"
                target = {"filesystem": {"repository": str(destination)}, "ssh": {"host": "cli-fixture"},
                          "testrepo": {"directory": str(destination)}, "testcas": {"directory": str(destination)}}[backend]
                remotes.add_remote(handle, b"upstream", backend.encode(), target)
        return path

    def observe(label, path, command, globals=()):
        before = native(path)["remotes"]
        row = o.observe(label, command, path, globals=globals)
        rows.append({key: row[key] for key in
                     ("label", "code", "status", "canonical", "changed", "heads", "tracking", "remotes")})
        rows[-1].update(output=[bytes.fromhex(value).decode().replace('"', '') for value in row["output"]],
                        beforeRemotes=[o.normalize(value).encode().hex() for value in before])

    for label, main, command in (
            ("merge-noop", "base", ["merge", "main", "--commit", ids["base"].hex()]),
            ("merge-ancestor", "next", ["merge", "main", "--commit", ids["base"].hex()]),
            ("merge-ff", "base", ["merge", "main", "forward", "--expected", ids["base"].hex()]),
            ("merge-tag", "base", ["merge", "main", "--tag", "release"]),
            ("merge-tracking", "base", ["merge", "main", "--tracking", "observed", "review"]),
            ("merge-stale", "base", ["merge", "main", "forward", "--expected", ids["side"].hex()]),
            ("merge-stale-noop", "base", ["merge", "main", "--commit", ids["side"].hex(), "--expected", ids["side"].hex()]),
            ("merge-default", "base", ["merge", "main", "source"]),
            ("merge-ff-reject", "base", ["merge", "main", "source", "--ff-only"]),
            ("merge-strict-unrelated", "base", ["merge", "main", "source", "--strict"]),
            ("merge-strict-clean", "clean", ["merge", "main", "--commit", ids["right"].hex(), "--strict"]),
            ("merge-strict-conflict", "left", ["merge", "main", "--commit", ids["right"].hex(), "--strict"]),
            ("merge-policy-usage", "base", ["merge", "main", "source", "--strict", "--ff-only"]),
            ("delete-tag", "base", ["ref", "delete", "release", "--ref-kind", "tag", "--expected", ids["next"].hex()]),
            ("delete-tag-stale", "base", ["ref", "delete", "release", "--ref-kind", "tag", "--expected", ids["base"].hex()]),
            ("delete-tag-absent-guard", "base", ["ref", "delete", "release", "--ref-kind", "tag", "--expected", "absent"]),
            ("delete-tag-uppercase", "base", ["ref", "delete", "release", "--ref-kind", "tag", "--expected", "A" * 32])):
        observe(label, setup(label, main), command)
    for backend in ("filesystem", "ssh", "testrepo", "testcas"):
        o.env["DML_TEST_CLI_SSH_REPO"] = str(o.directory / backend / "remote")
        for case, main, flags in (("pull-ff", "base", []), ("pull-default-reject", "joined", []),
                                 ("pull-merge", "joined", ["--merge"]), ("pull-strict", "joined", ["--strict"]),
                                 ("pull-stale", "base", ["--expected", ids["side"].hex()]),
                                 ("pull-policy-usage", "base", ["--ff-only", "--strict"])):
            label = backend + "-" + case
            path = setup(label, main, backend)
            observe(label, path, ["pull", "upstream", "review", "--into", "main", "--state", work / (label + "-state"), *flags])
    with repo(source) as handle:
        base_data = export_commit(handle, ids["base"])
    destination = o.directory / "filesystem" / "remote"
    for label in ("pull-paused", "pull-paused-retarget"):
        path, state = work / label, work / (label + "-state")
        with repo(path, True) as handle:
            import_expected(handle, base_data, b"main", None)
            remotes.add_remote(handle, b"upstream", b"filesystem", {"repository": str(destination)})
        observe(label, path, ["pull", "upstream", "review", "--into", "main", "--state", state],
                globals=("--piece-budget", "1"))
        if label == "pull-paused-retarget":
            with repo(path) as handle:
                remotes.retarget_remote(handle, b"upstream", b"filesystem", {"repository": str(destination)},
                                        b"filesystem", {"repository": str(o.directory / "ssh" / "remote")})
        observe("pull-resume" if label == "pull-paused" else "pull-resume-retargeted", path,
                ["resume", "--state", state])
    return [{"attempts": rows}]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("histories", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--testrepo-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--ssh-exe", type=Path, required=True)
    parser.add_argument("--dml", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner = args.scanner.absolute()
    args.dml = args.dml.absolute() if args.dml else None
    with TemporaryDirectory(prefix="dml-cli-workflow-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        executables = directory / "bin"
        executables.mkdir()
        for name, path in (("dml-remote-testrepo", args.testrepo_exe), ("dml-remote-testcas", args.testcas_exe), ("ssh", args.ssh_exe)):
            shutil.copy2(path, executables / (name + (".exe" if os.name == "nt" else "")))
        o = Observer(directory, args)
        o.env.update(PATH=str(executables) + os.pathsep + os.environ["PATH"],
                     DML_TEST_ADAPTER_PYTHON=sys.executable,
                     DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute()),
                     DML_TEST_PYTHON=sys.executable,
                     DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("cli_ssh_fixture.py").absolute()))
        path, ids = administrative(o)
        datums(o, path)
        remote_admin(o, path, ids)
        for backend in ("filesystem", "ssh", "testrepo", "testcas"):
            sync_backend(o, backend)
        observations = [{"attempts": o.rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        histories = read_histories(quint_command(args), args.histories.absolute(), verdict_dir / "histories.itf.json", ["init"])
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations,
                            imports=(args.histories.absolute(),))
        check_verdicts(histories, observations, verdicts)
        merged = merge_workflow(o)
        merge_rules = args.rules.absolute().with_name("cli_merge_workflow_rules.qnt")
        merge_verdict_dir = directory / "merge-verdicts"
        merge_verdict_dir.mkdir()
        merge_histories = read_histories(quint_command(args), merge_rules.with_name("cli_merge_workflow_histories.qnt"),
                                         merge_verdict_dir / "histories.itf.json", ["init"])
        merge_verdicts = evaluate(quint_command(args), merge_rules, merge_verdict_dir, merged)
        check_verdicts(merge_histories, merged, merge_verdicts)
        if args.evidence:
            args.evidence.with_name(args.evidence.stem + "-merge.json").write_text(json.dumps(merged, indent=2) + "\n")
    print(f"public dml CLI: {len(o.rows)} subprocess observations accepted by Quint")


if __name__ == "__main__":
    main()
