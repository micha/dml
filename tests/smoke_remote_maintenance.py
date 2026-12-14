"""Opt-in installed M4 over real OpenSSH and SDK/SigV4 S3 loopbacks.

No installed methods are patched. Not external SSH deployment or AWS/IAM/TLS
coverage. Keep the evidence directory new and run outside the checkout.
"""

import argparse
from contextlib import contextmanager
from hashlib import sha256
from io import BytesIO
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from types import SimpleNamespace

import daggerml as dml
from daggerml import _incremental_sync as sync
from smoke_cli_loopback import ssh_server
from smoke_porcelain_backends import author, environment
from s3_loopback_support import s3_adapter_environment, s3_server


def exercise(work, args, backend):
    work.mkdir()
    peer, source_path, receiver_path = (work / name for name in ("peer", "source", "receiver"))
    with dml.open(peer, create=True, default_branch=None):
        pass
    rows = []

    def cli(repo, *operands, config=None, expected="ok"):
        command = [str(args.dml), "--json", "-R", str(repo), "--timeout", "60"]
        if config:
            command += ["--ssh-config", str(config)]
        result = subprocess.run([*command, *map(str, operands)], capture_output=True, text=True,
                                cwd=work, timeout=180)
        if expected == "ok":
            assert result.returncode == 0 and not result.stderr, (command, result)
            value = json.loads(result.stdout)
        else:
            assert result.returncode in (1, 2) and not result.stdout and expected in result.stderr, (command, result)
            value = None
        rows.append({"command": list(map(str, operands)), "status": expected, "code": result.returncode})
        return value

    def snapshot(repo):
        return {kind: {name: getattr(repo.refs.remotes["origin"], kind)[name].id.hex()
                       for name in getattr(repo.refs.remotes["origin"], kind)} for kind in ("heads", "tags")}

    @contextmanager
    def transport():
        if backend == "ssh":
            disabled = work / "disabled"
            disabled.mkdir()
            with ssh_server(disabled, peer, args.dml, args.sshd) as (config, _, _, _):
                with dml.open(source_path, create=True) as source:
                    source.remotes["origin"] = dml.SshRemote(host="dml-cli-loopback")
                for command in (("gc", "--inspect"), ("gc", "--collect"), ("staging", "inspect")):
                    cli(source_path, *command, "--remote", "origin", config=config, expected="unsupported_profile")
                cli(source_path, "staging", "cleanup", "--remote", "origin", "--expected", "0" * 64,
                    "--quiescent", config=config, expected="unsupported_profile")
                # Bypass client feature checks to prove server privilege checks.
                from daggerml._incremental_ssh import SSHEndpoint
                from daggerml._sync_files import SyncError
                for operation in ("gc_inspect", "gc_collect", "staging_inspect", "staging_cleanup"):
                    try:
                        with SSHEndpoint("dml-cli-loopback", str(config), 60) as remote:
                            remote.capabilities()
                            remote.request(operation, **({"expected": "0" * 64, "quiescent": True}
                                                         if operation == "staging_cleanup" else {}))
                    except SyncError as error:
                        assert error.status == "unsupported_profile", error.status
                    else:
                        raise AssertionError("server accepted unauthorized " + operation)
                rows.append({"label": "server-direct-rpc-default-denial", "status": "ok"})
            enabled = work / "enabled"
            enabled.mkdir()
            with ssh_server(enabled, peer, args.dml, args.sshd,
                            serve_flags=("--allow-gc", "--allow-staging-cleanup")) as (config, marker, _, _):
                yield dml.SshRemote(host="dml-cli-loopback"), {"ssh_config": str(config), "timeout": 60}, config, marker
        else:
            with s3_server(work) as server:
                with s3_adapter_environment(work, server, adapter=args.s3_adapter) as changes, environment(changes):
                    yield dml.S3Remote(bucket="dml-full-fixture", prefix="maintenance", region="us-east-1"), {}, None, None
                    assert not server.failures, server.failures

    with transport() as (descriptor, options, config, marker):
        with dml.open(source_path, create=not source_path.exists()) as source:
            if "origin" not in source.remotes:
                source.remotes["origin"] = descriptor
            main = source.refs.heads["main"]
            source.refs.heads["side"] = main
            side = source.refs.heads["side"]
            initial = author(main, "main", bytes(range(256)) * 8)
            second = author(side, "side", b"side" * 2048)
            origin = source.remotes["origin"].with_options(**options)
            operation = origin.prepare([main, side], state=work / "initial", operation_id="maintenance-batch")
            operation.resume()
            with dml.open(receiver_path, create=True) as receiver:
                receiver.remotes["origin"] = descriptor
                incoming = receiver.remotes["origin"].with_options(**options)
                if backend == "ssh":
                    def cleanup():
                        inspected = cli(receiver_path, "staging", "inspect", "--remote", "origin", config=config)
                        assert inspected["cleanup_allowed"], inspected
                        cli(receiver_path, "staging", "cleanup", "--remote", "origin", "--expected",
                            inspected["token"], "--quiescent", config=config)
                        return inspected["token"]
                    def paused(state, batch=False, name="main"):
                        try:
                            (incoming.fetch if batch else incoming.refs.heads[name].fetch)(state=state, piece_budget=0)
                        except dml.PausedError:
                            return dml.SyncOperation.load(state, repository=receiver, **options)
                        raise AssertionError("fetch did not pause")
                    selected = paused(work / "single")
                    advanced = author(main, "advance", 3)
                    origin.push(main)
                    old_token = cleanup()
                    assert selected.resume().id == initial.id
                    cli(receiver_path, "staging", "cleanup", "--remote", "origin", "--expected", old_token,
                        "--quiescent", config=config, expected="invalid_state")
                    rows.append({"label": "single-cleanup-recovery-after-head-advance", "status": "ok"})
                    atomic = paused(work / "batch", batch=True)
                    cleanup()
                    recovered = atomic.resume()
                    assert recovered["heads"]["main"].id == advanced.id
                    assert recovered["heads"]["side"].id == second.id
                    rows.append({"label": "distinct-batch-cleanup-recovery", "status": "ok"})
                    # Deletion and force-push both leave native bytes but revoke
                    # wire recovery unless another live head/tag path remains.
                    for label, revoke in (("deleted", "delete"), ("force-pushed", "force")):
                        source.refs.heads[label] = side
                        author(source.refs.heads[label], label, label.encode() * 1024)
                        origin.push(source.refs.heads[label])
                        pending = paused(work / label, name=label)
                        before = snapshot(receiver)
                        if revoke == "delete":
                            del origin.refs.heads[label]
                        else:
                            del source.refs.heads[label]
                            source.refs.heads[label] = main
                            origin.push(source.refs.heads[label], force=True)
                        # Drop side too, otherwise it still authorizes its root.
                        if label == "deleted":
                            del origin.refs.heads["side"]
                        cleanup()
                        try:
                            pending.resume()
                        except dml.NotFoundError:
                            pass
                        else:
                            raise AssertionError("unreachable root recovered")
                        assert snapshot(receiver) == before
                        rows.append({"label": label + "-root-rejected", "status": "ok"})
                    source.refs.heads["batch-gone"] = side
                    author(source.refs.heads["batch-gone"], "unique-batch-root", b"batch-gone" * 1024)
                    origin.push(source.refs.heads["batch-gone"])
                    pending = paused(work / "batch-one-unreachable", batch=True)
                    before = snapshot(receiver)
                    del origin.refs.heads["batch-gone"]
                    cleanup()
                    try:
                        pending.resume()
                    except dml.NotFoundError:
                        pass
                    else:
                        raise AssertionError("batch recovered with one unreachable root")
                    assert snapshot(receiver) == before
                    rows.append({"label": "one-unreachable-batch-root-rejected", "status": "ok"})
                    # An unreferenced publication's native v1 receipt survives,
                    # but does not keep its unique commit closure alive.
                    report = cli(receiver_path, "gc", "--remote", "origin", "--inspect", config=config)
                    assert report["clean"]
                    result = cli(receiver_path, "gc", "--remote", "origin", "--collect", config=config)
                    assert result["removed"] > 0
                    info = origin.receipts.inspect("maintenance-batch")
                    assert len(info.updates) == 2
                    assert operation.lookup()["heads"]["side"] == second.id
                    marker.touch()
                    cli(receiver_path, "gc", "--remote", "origin", "--collect", config=config, expected="outcome_unknown")
                    assert cli(receiver_path, "gc", "--remote", "origin", "--inspect", config=config)["clean"]
                else:
                    # M04 retains catalogued whole packs, not receipt closures,
                    # after every live ref disappears; sweep only an unlisted key.
                    origin.update(delete=[origin.refs.heads["main"], origin.refs.heads["side"]])
                    runtime = SimpleNamespace(map_size=64 << 20, timeout=60, pack_cache=None, runtime_options={})
                    target = {"backend": "s3", "bucket": "dml-full-fixture", "prefix": "maintenance", "region": "us-east-1"}
                    payload = b"unreferenced-loopback-pack"
                    with sync.endpoint(target, runtime) as remote:
                        remote.capabilities()
                        digest = sha256(payload).hexdigest()
                        assert remote.store.put_immutable("packs/" + digest, len(payload), digest, BytesIO(payload))
                    before = snapshot(source)
                    inspected = cli(source_path, "gc", "--remote", "origin", "--inspect")
                    assert inspected["live"]["count"] > 0 and inspected["unreachable"]["count"] > 0
                    collected = cli(source_path, "gc", "--remote", "origin", "--expected", inspected["token"], "--quiescent")
                    assert collected["removed"] > 0
                    after = cli(source_path, "gc", "--remote", "origin", "--inspect")
                    assert after["live"] == inspected["live"] and after["unreachable"]["count"] == 0
                    assert snapshot(source) == before
                    assert operation.lookup()["heads"] == {"main": initial.id, "side": second.id}
                    for info in origin.receipts.list():
                        origin.receipts.prune(info.operation_id, expected=info.token)
                    unreferenced = origin.gc_inspect(deep=True)
                    assert unreferenced.deep and unreferenced.heads == unreferenced.tags == unreferenced.receipts == 0
                    assert unreferenced.live.count == after["live"]["count"] and unreferenced.live.bytes == after["live"]["bytes"]
                    cli(source_path, "staging", "inspect", "--remote", "origin", expected="unsupported_profile")
                    cli(source_path, "gc", "--remote", "origin", "--collect", expected="invalid_argument")
                    rows.append({"label": "sdk-packed-catalog-retained-without-refs-or-receipts", "status": "ok"})
                # M5 adds immutable public reports on the same live endpoints.
                public = origin.gc_inspect()
                assert isinstance(public, dml.GcReport)
                if backend == "ssh":
                    assert public.clean and public.stats.heads > 0
                    assert origin.gc().removed >= 0
                    staged = origin.staging.inspect()
                    assert isinstance(staged, dml.StagingReport) and staged.cleanup_allowed
                    assert origin.staging.cleanup(expected=staged.token).removed_files >= 0
                else:
                    assert public.collectible and public.live.count > 0
                    assert origin.gc(expected=public.token, quiescent=True).removed == 0
                    try:
                        origin.staging.inspect()
                    except dml.UnsupportedProfileError:
                        pass
                    else:
                        raise AssertionError("CAS native staging accepted")
                assert all(isinstance(info, dml.ReceiptInfo) for info in origin.receipts.list())
                assert source.stats().heads > 0 and source.check().clean
                assert source.log(main, limit=1)[0].id == main.id
                assert isinstance(dml.inspect_state(operation.state_path), dml.StateReport)
                operation.discard()
                assert not operation.state_path.exists()
                rows.append({"label": "public-maintenance-and-completed-state-discard", "status": "ok"})
    report = {"backend": backend, "checks": len(rows), "rows": rows}
    (work / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps({"backend": backend, "checks": len(rows), "status": "ok"}), flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence", type=Path)
    parser.add_argument("--backend", choices=("ssh", "s3", "all"), default="all")
    parser.add_argument("--dml", type=Path, required=True)
    parser.add_argument("--sshd", type=Path, default=Path("/usr/sbin/sshd"))
    parser.add_argument("--s3-adapter", type=Path)
    args = parser.parse_args()
    assert "site-packages" in Path(dml.__file__).parts, dml.__file__
    assert not os.environ.get("PYTHONPATH"), "unset PYTHONPATH for installed evidence"
    args.dml = args.dml.resolve()
    args.evidence = args.evidence.resolve()
    args.evidence.mkdir(exist_ok=False)
    backends = ("ssh", "s3") if args.backend == "all" else (args.backend,)
    reports = [exercise(args.evidence / backend, args, backend) for backend in backends]
    (args.evidence / "report.json").write_text(json.dumps(reports, indent=2) + "\n")


if __name__ == "__main__":
    main()
