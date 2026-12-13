"""Report one-C-call observations; independent Quint rules decide contracts."""
import argparse
import json
from hashlib import sha256
from pathlib import Path
from runpy import run_path
import subprocess
from tempfile import TemporaryDirectory
from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")


CAPS = [dict(profile="dml-incremental-sync-v1", inventory_scope="typed-sha256", identity="a" * 64,
             piece_max=16777240, manifest_max=2147483648, count_max=16777216, total_max=1099511627776,
             ref_kinds=["head", "tag"], batch_max=256,
             features=["has_batch", "list_heads", "push_receipts", "atomic_batch"]),
        dict(protocol="dml-remote-adapter-v1", mode="cas-store", identity="a" * 64, checksum="sha256",
             limits=dict(object_max=2147483648, metadata_max=1048576, batch_max=256), features=["head_batch"])]
# Independent packed/DMLL/DMLM vectors; never a production capture oracle.
VECTORS = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
STREAM, MANIFEST = VECTORS["vector"]([VECTORS["CHILD"]], VECTORS["FRAMES"])
ROOT, STREAM_HASH, MANIFEST_HASH = VECTORS["CHILD"].hex(), sha256(STREAM).hexdigest(), sha256(MANIFEST).hexdigest()
INTENT = dict(profile="dml-sync-operation-v1", version=1, action="push", target=dict(backend="plugin", label="x"),
              operation_id="replay", updates=[dict(kind="head", name="main", op="put", expected=None, target=ROOT)],
              roots=[ROOT], pointers=[dict(ref_kind="head", root=ROOT, stream_sha256=STREAM_HASH, manifest_sha256=MANIFEST_HASH)],
              stream_sha256=STREAM_HASH, manifest_sha256=MANIFEST_HASH, local=None)
SELECTION = dict(roots=[], pointers=[], manifest_sha256="c" * 64, stream_sha256="b" * 64)


def histories():
    result = {}
    for mode in ("repo", "cas"):
        result["receipt_" + mode] = ["create_" + mode, "next", "caps:1", "next", "found:2", "next",
            "unreaped:3", "finish:3", "closed:3", "finish:3", "next", "integrated:4", "next", "destroy"]
        result["cancel_" + mode] = ["create_" + mode, "next", "cancel:1", "next", "badclose:2", "finish:2", "next", "destroy"]
        result["wrong_mode_" + mode] = ["create_" + mode, "next", "wrongcaps:1", "complete:1", "caps:1", "next", "found:2", "next", "closed:3", "finish:3", "next", "destroy"]
    result["original_snapshot"] = ["create_cas", "next", "caps:1", "next", "absent:2", "next", "snapshot:3", "next", "newer:4", "complete:4", "next", "failure:5", "next", "closed:6", "finish:6", "next", "destroy"]
    result["select_repo"] = ["create_select_repo", "next", "caps:1", "next", "selected:2", "next", "closed:3", "finish:3", "next", "integrated:4", "next", "destroy"]
    result["select_cas"] = ["create_select_cas", "next", "caps:1", "next", "snapshot:2", "next", "complete:3", "next", "closed:4", "finish:4", "next", "integrated:5", "next", "destroy"]
    return result


def python_observe(steps, directory):
    handle = None
    rows = []
    protocol = "ssh"
    for op in steps:
        row = dict(op=op, status="ok", kind="", sequence=0, count=0, attempted=False, acknowledged=False, failure="")
        try:
            if op.startswith("create"):
                protocol = "cas-store" if "cas" in op else "ssh"
                if "select" in op:
                    handle = core.sync_driver_open(None, directory, protocol=protocol,
                        selection=encoded(dict(op="select_batch", updates=[])), target=encoded(INTENT["target"]))
                else:
                    handle = core.sync_driver_open(encoded(INTENT), directory, protocol=protocol)
            elif op == "next":
                action = core.sync_driver_next(handle)
                row.update({key: action[key] for key in ("kind", "sequence", "attempted", "acknowledged", "failure")}, count=len(action["rows"]))
            elif op == "destroy":
                core.sync_driver_close(handle); handle = None
            else:
                name, sequence = op.split(":"); values = {}; event = name
                if name in ("caps", "wrongcaps"):
                    index = int(protocol == "cas-store")
                    if name == "wrongcaps": index = 1 - index
                    event, values = "capabilities", {"bytes": encoded(CAPS[index])}
                elif name == "absent": event = "not_found"
                elif name in ("snapshot", "newer"): event = "metadata"
                elif name == "selected": values = {"bytes": encoded(SELECTION)}
                elif name == "failure": values = {"failure": "transport_error"}
                elif name in ("closed", "badclose", "unreaped"):
                    event = "closed"
                    values = dict(close_ack=name != "badclose", eof=name != "badclose", exit_ok=name != "badclose", reaped=name != "unreaped")
                core.sync_driver_event(handle, int(sequence), event, **values)
        except core.Error as error:
            row["status"] = error.args[0]
        rows.append(row)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__); add_quint_arguments(parser)
    parser.add_argument("fixture", type=Path); parser.add_argument("rules", type=Path)
    args = parser.parse_args(); observations = []; traces = []
    with TemporaryDirectory(prefix="m22-driver-core-", dir=Path.cwd()) as temporary:
        work = Path(temporary).resolve(strict=True)
        for name, data in (("intent", INTENT), ("repo", CAPS[0]), ("cas", CAPS[1]), ("selected", SELECTION)):
            (work / name).write_bytes(encoded(data))
        for name, steps in histories().items():
            native_dir = work / (name + "-native"); native_dir.mkdir()
            python_dir = work / (name + "-python"); python_dir.mkdir()
            for directory in (native_dir, python_dir):
                (directory / "manifests").mkdir()
                (directory / "manifests" / MANIFEST_HASH).write_bytes(MANIFEST)
            result = subprocess.run([str(args.fixture.absolute()), str(native_dir), *(str(work / name) for name in ("intent", "repo", "cas", "selected")), *steps], check=True, capture_output=True, text=True)
            native = [json.loads(line) for line in result.stdout.splitlines()]
            for implementation, rows in (("native", native), ("python", python_observe(steps, python_dir))):
                observations.append(dict(name=name, implementation=implementation, attempts=rows))
                traces.append([dict(op=step, args=[]) for step in steps])
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts(traces, observations, verdicts)
    print(f"Sync driver core: {len(observations)} native/Python histories, {sum(map(len, traces))} one-call steps accepted by Quint")


if __name__ == "__main__": main()
