"""Observe native error inspection, caller stream assembly and local index isolation."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core
from daggerml._record_stream import export_stream
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    fixture = Path(__file__).resolve().parents[1] / "spec/native_index_error_fixture.qnt"
    stream = bytes.fromhex(re.search(r'pure val goodStream = "([0-9a-f]+)"', fixture.read_text())[1])
    rows = []

    def observe(label, value):
        rows.append({"label": label, "value": value if label == "stream" else json.dumps(value, sort_keys=True, separators=(",", ":")).replace('"', "'")})

    with TemporaryDirectory(prefix="dml-native-index-error-") as temporary:
        work = Path(temporary).resolve(strict=True)
        source, dest = work / "source", work / "dest"
        incoming = work / "input.dmll"
        incoming.write_bytes(stream)
        repo = core.repo_open(source, True)
        try:
            root = core.repo_import_file(repo, incoming, work / "scratch")
            tx = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_index_create(tx, b"private", root)
                core.txn_ref_create(tx, b"public", root)
                core.txn_remote_create(tx, b"origin", b"filesystem", json.dumps({"repository": str(source)}, sort_keys=True, separators=(",", ":")).encode())
                core.txn_commit(tx)
            finally:
                core.txn_abort(tx)
            tx = core.txn_begin(repo, core.TXN_READ)
            try:
                stats = core.txn_stats(tx)
                observe("stats", [len(stats), stats["index"], stats["heads"]])
            finally:
                core.txn_abort(tx)
            output = work / "captured.dmll"
            export_stream(repo, root, output)
            observe("stream", output.read_bytes().hex())
        finally:
            core.repo_close(repo)
        receiver = core.repo_open(dest, True)
        try:
            received = core.repo_import_file_staged(receiver, output, work / "scratch", b"received")
            tx = core.txn_begin(receiver, core.TXN_READ)
            try:
                observe("roundtrip", [received.hex(), len(core.txn_index_list(tx)), core.txn_check_integrity(tx)["reachable_objects"]])
            finally:
                core.txn_abort(tx)
        finally:
            core.repo_close(receiver)

        def cli(*command):
            result = subprocess.run([sys.executable, "-B", "-m", "daggerml", "--json", "--repo", str(source), *command],
                                    text=True, capture_output=True, env=os.environ)
            if result.returncode:
                raise RuntimeError(f"CLI {command!r}: {result.stderr}")
            return json.loads(result.stdout)

        observe("datum", cli("inspect", "datum", "36520c68576e56e719a7fcd0271ce280"))
        observe("node", cli("inspect", "node", "d6c076cfb64ff7e015c3b375ad3ba397"))
        observe("inventory", cli("ls-remote", "origin", "--ref-kind", "all"))
        evidence = [{"attempts": rows}]
        verdict_dir = work / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, evidence, [fixture])
        check_verdicts([[{"op": row["label"], "args": []} for row in rows]], evidence, verdicts)
    print("Native index/error CLI and stream workflow passed.")


if __name__ == "__main__":
    main()
