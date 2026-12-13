"""Single-call snapshot-export replay; Quint, not the runner, decides verdicts."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import struct
from tempfile import TemporaryDirectory

from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command
from test_stream_grammar import TREE, BASE, CHILD, PACKED


def observe(directory):
    repo = core.repo_open(directory / "source", True)
    tx = core.txn_begin(repo, core.TXN_WRITE)
    for kind, packed in zip((core.REC_TREE, core.REC_COMMIT, core.REC_COMMIT), PACKED):
        core.txn_put_object(tx, kind, packed)
    core.txn_ref_create(tx, b"main", CHILD)
    core.txn_tag_create(tx, b"release", BASE)
    core.txn_commit(tx)
    tx = core.txn_begin(repo, core.TXN_READ)
    attempts = []
    names = {TREE: "tree", BASE: "base", CHILD: "child"}

    def export(label, roots=(), selections=(), reachable=False, existing=False):
        path = directory / (label + ".dmll")
        if existing:
            path.write_bytes(b"caller-owned")
        status, cause, value = "ok", "", []
        # Exactly one native API call in this observed replay step.
        try:
            result = core.txn_export_file(tx, path, directory, roots, selections, reachable)
            raw = path.read_bytes()
            magic, version, count, reserved, records = struct.unpack_from("<4sIIIQ", raw)
            position, frames = 24 + count * 16, []
            for _ in range(records):
                kind, zero, size, identifier = struct.unpack_from("<HHI16s", raw, position)
                frames.append(f"{kind}:{names.get(identifier, identifier.hex())}:{zero}")
                position += 24 + size
            header = f"{magic.decode()}:{version}:{reserved}:{position == len(raw)}"
            value = [",".join(names.get(root, root.hex()) for root in result["roots"]),
                str(result["record_count"]), str(result["total_bytes"]), result["sha256"].hex(),
                sha256(raw).hexdigest(), header, ",".join(frames)]
        except core.Error as error:
            status = error.args[0]
            cause = error.cause
        attempts.append(dict(label=label, status=status, cause=cause, value=value,
                             output=path.exists(), preserved=not existing or path.read_bytes() == b"caller-owned",
                             scratch=bool(list(directory.glob(".dml-export-*")))))
        return path

    export("empty")
    scalar = export("scalar", (BASE,))
    export("child", (CHILD,))
    export("union", (BASE, CHILD, BASE))
    export("head", selections=((core.REF_HEAD, b"main", None),))
    export("tag", selections=((core.REF_TAG, b"release", None),))
    export("guard-match", (CHILD,), ((core.REF_HEAD, b"main", CHILD),))
    export("guard-mismatch", (bytes(16),), ((core.REF_HEAD, b"main", BASE),))
    export("missing", (bytes(16),))
    export("wrong-kind", (TREE,))
    export("live-ancestor", (BASE,), reachable=True)
    export("existing", (BASE,), existing=True)
    core.txn_abort(tx)
    tx = core.txn_begin(repo, core.TXN_WRITE)
    core.txn_ref_delete_expected(tx, b"main", CHILD)
    core.txn_tag_delete_expected(tx, b"release", BASE)
    core.txn_index_create(tx, b"retained", CHILD)
    core.txn_tracking_ref_advance_expected(tx, b"origin", b"retained", CHILD, None)
    core.txn_commit(tx)
    tx = core.txn_begin(repo, core.TXN_READ)
    export("unreachable", (BASE,), reachable=True)
    core.txn_abort(tx)
    core.repo_close(repo)
    receiver = core.repo_open(directory / "receiver", True)
    status, root = "ok", ""
    try:
        # A separate single-call import step checks independent native roundtrip.
        root = names[core.repo_import_file(receiver, scalar, directory / "import-index")]
    except core.Error as error:
        status = error.args[0]
    attempts.append(dict(label="roundtrip", status=status, cause="", value=[root],
                         output=scalar.exists(), preserved=True,
                         scratch=(directory / "import-index").exists()))
    core.repo_close(receiver)
    return attempts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-snapshot-replay-") as temporary:
        work = Path(temporary).resolve(strict=True)
        attempts = observe(work)
        observations = [dict(attempts=attempts)]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n", encoding="utf-8")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[dict(op=a["label"].replace("-", "_"), args=[]) for a in attempts]], observations, verdicts)
    print(f"Native snapshot export: {len(attempts)} one-call observations accepted by Quint")


if __name__ == "__main__":
    main()
