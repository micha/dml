"""Opt-in installed M3 tag conformance through real local restricted OpenSSH.

The external test-only byte relay can drop a committed reply; neither installed
client/server nor native library methods are patched. Not remote-host evidence.
"""
import argparse
import json
from pathlib import Path
import shutil
from tempfile import TemporaryDirectory

from daggerml import core, remotes
from sync_test_helpers import repo, seed
from native_stream_helpers import import_expected
from smoke_cli_loopback import Client, ssh_server


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dml", type=Path, required=True)
    parser.add_argument("--sshd", default=shutil.which("sshd") or "/usr/sbin/sshd")
    parser.add_argument("--evidence", type=Path, required=True)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-m3-openssh-") as tmp:
        work = Path(tmp).resolve(strict=True)
        source, remote, local = (work / role for role in ("source", "remote", "local"))
        ids, base = seed(source)
        for path in (remote, local):
            with repo(path, True) as handle:
                if path == local:
                    import_expected(handle, base, b"main", None)
        for path in (source, local):
            with repo(path) as handle:
                remotes.add_remote(handle, b"upstream", b"ssh", {"host": "dml-cli-loopback"})
        with ssh_server(work, remote, args.dml.absolute(), args.sshd) as (config, marker, wire, stranger):
            client = Client(work, args.dml.absolute(), config=config, ssh_wire=wire)
            root = ids["merge"].hex()
            client.run("push-tag", source, "push", "--ref-kind", "tag", "upstream", "release",
                       "--source-id", root, "--expected", "absent", "--operation-id", "release", "--state", work / "push")
            first_sent = client.rows[-1]["piece_body_sent"]
            assert first_sent > 0
            client.run("same-tip-absent-only", source, "push", "--ref-kind", "tag", "upstream", "release",
                       "--source-id", root, "--expected", "absent", "--operation-id", "same", "--state", work / "same",
                       status="invalid_state")
            client.run("native-dedup", source, "push", "--ref-kind", "tag", "upstream", "copy",
                       "--source-id", root, "--expected", "absent", "--operation-id", "copy", "--state", work / "copy")
            assert client.rows[-1]["piece_body_sent"] == 0
            client.run("head-default-not-tag", local, "tip", "upstream", "release", status="not_found")
            client.run("typed-list", local, "ls-remote", "--ref-kind", "all", "upstream")
            assert client.rows[-1]["result"] == [{"kind": "tag", "name": name, "id": root} for name in ("copy", "release")]
            client.run("fetch-tag", local, "fetch", "--ref-kind", "tag", "upstream", "release", "--source-id", root,
                       "--expected", "absent", "--state", work / "fetch")
            with repo(local) as handle:
                txn = core.txn_begin(handle, core.TXN_READ)
                try:
                    assert core.txn_tracking_tag_get(txn, b"upstream", b"release") == ids["merge"]
                    assert core.txn_tag_list(txn) == [] and core.txn_tracking_ref_list(txn) == []
                    assert core.txn_ref_list(txn) == [(b"main", ids["base"])]
                finally:
                    core.txn_abort(txn)
            unknown = work / "unknown"
            marker.touch()
            client.run("lost-tag-reply", source, "push", "--ref-kind", "tag", "upstream", "uncertain", "--source-id", root,
                       "--expected", "absent", "--operation-id", "unknown", "--state", unknown, status="outcome_unknown")
            shutil.rmtree(unknown / "data")
            shutil.rmtree(source)
            client.run("historical-tag-lookup", work / "missing", "lookup", unknown)
            client.run("historical-tag-resume", work / "missing", "resume", unknown)
            assert all(row["piece_body_sent"] == row["piece_body_received"] == 0 for row in client.rows[-2:])
            with repo(remote) as handle:
                txn = core.txn_begin(handle, core.TXN_READ)
                try:
                    assert len(core.txn_push_receipt_list(txn)) == 3
                    assert core.txn_ref_list(txn) == []
                finally:
                    core.txn_abort(txn)
            args.evidence.write_text(json.dumps({"kind": "real-local-openssh-external-byte-relay", "attempts": client.rows}, indent=2), encoding="ascii")
    print("installed typed-tag real local OpenSSH conformance passed (9 checks)")


if __name__ == "__main__":
    main()
