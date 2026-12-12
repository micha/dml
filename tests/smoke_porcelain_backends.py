"""Opt-in actual installed public porcelain over OpenSSH and SDK/SigV4 S3.

Run outside the checkout with only the newly built core wheel in this Python;
--s3-adapter may name a separate adapter-only installation. Transport faults are
owned external test fixtures, never patched installed methods. This is local
loopback evidence, not external SSH deployment or AWS/IAM/TLS coverage.
"""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import sys

import daggerml as dml
from smoke_cli_loopback import ssh_server
from s3_loopback_support import s3_adapter_environment, s3_server, wire_snapshot


@contextmanager
def environment(changes):
    previous = dict(os.environ)
    os.environ.update(changes)
    os.environ.pop("PYTHONPATH", None)
    try:
        yield
    finally:
        os.environ.clear()
        os.environ.update(previous)


def author(head, name, value):
    with head.dag(name) as dag:
        dag.commit(value)
    return head.commit


def exercise(work, args, backend):
    work.mkdir()
    peer = work / "peer"
    with dml.open(peer, create=True, default_branch=None):
        pass
    rows = []

    @contextmanager
    def transport():
        if backend == "ssh":
            with ssh_server(work, peer, args.dml, args.sshd,
                            serve_flags=("--allow-gc", "--allow-staging-cleanup")) as (config, marker, wire, _):
                def snapshot():
                    return [json.loads(line) for line in wire.read_text().splitlines()] if wire.exists() else []
                yield (dml.SshRemote(host="dml-cli-loopback"), {"ssh_config": str(config), "timeout": 60},
                       snapshot, lambda: marker.touch(), lambda: marker.write_text("close"))
        else:
            with s3_server(work) as server:
                with s3_adapter_environment(work, server, adapter=args.s3_adapter) as changes, environment(changes):
                    def fault():
                        with server.lock:
                            server.fault = "lost_ack"
                    close_marker = work / "fail-adapter-close"
                    os.environ["DML_S3_LOOPBACK_CLOSE_MARKER"] = str(close_marker)
                    yield (dml.S3Remote(bucket="dml-full-fixture", prefix="porcelain", region="us-east-1"),
                           {"runtime_options": {"head_workers": 4}, "timeout": 60}, lambda: wire_snapshot(server), fault,
                           lambda: close_marker.touch())
                    assert not server.failures, server.failures

    with transport() as (descriptor, options, snapshot, lose_ack, lose_close):
        def call(label, function, expected_error=None):
            before = len(snapshot())
            try:
                result = function()
            except dml.DmlError as error:
                if expected_error is None or not isinstance(error, expected_error):
                    raise
                result = error
                status = error.status
            else:
                assert expected_error is None, f"{label}: expected {expected_error.__name__}"
                status = "ok"
            wire = snapshot()[before:]
            if backend == "ssh":
                sent = sum(row["bytes"] for row in wire if row["kind"] == "pieces" and row["op"] == "put")
                received = sum(row["bytes"] for row in wire if row["kind"] == "pieces" and row["op"] == "get")
            else:
                sent = sum(row["request_body_bytes"] for row in wire if "/pieces/" in row.get("key", ""))
                received = sum(row["response_body_bytes"] for row in wire if "/pieces/" in row.get("key", ""))
            # The SSH relay records payload events; the SDK fixture records all
            # HTTP requests. Never mislabel the SSH count as all control RPCs.
            rows.append({"label": label, "status": status, "piece_body_sent": sent, "piece_body_received": received,
                         "observed_wire_events": len(wire)})
            print(json.dumps({"backend": backend, **rows[-1]}), flush=True)
            return result, rows[-1]

        source_path, receiver_path = work / "source", work / "receiver"
        with dml.open(source_path, create=True) as source:
            head = source.refs.heads["main"]
            initial = author(head, "payload", bytes(range(256)) * 8)
            source.remotes["origin"] = descriptor
            origin = source.remotes["origin"].with_options(**options)
            operation = origin.prepare(head, state=work / "push", operation_id="public-initial")
            _, paused = call("paused-push", lambda: operation.resume(piece_budget=0), dml.PausedError)
            assert paused["piece_body_sent"] == 0
            assert "main" not in source.refs.remotes["origin"].heads
            result, pushed = call("resume-push", lambda: dml.SyncOperation.load(operation.state_path, repository=source,
                                                                                **options).resume())
            assert result.id == initial.id and pushed["piece_body_sent"] > 0
            source.refs.tags["v0"] = head
            tag_operation = origin.prepare(source.refs.tags["v0"], state=work / "tag-push", operation_id="public-tag")
            result, dedup = call("tag-push-native-dedup", tag_operation.resume)
            assert result.id == initial.id and result.tag_name is None and dedup["piece_body_sent"] == 0
            with dml.open(receiver_path, create=True) as receiver:
                receiver.remotes["origin"] = descriptor
                incoming = receiver.remotes["origin"].with_options(**options)
                local = receiver.refs.heads["main"]
                original = local.id
                error, _ = call("paused-fetch", lambda: incoming.refs.tags["v0"].fetch(
                    state=work / "fetch", operation_id="public-fetch", piece_budget=0), dml.PausedError)
                assert error.operation.operation_id == "public-fetch"
                assert "v0" not in receiver.refs.remotes["origin"].tags
                fetched, body = call("resume-fetch", lambda: dml.SyncOperation.load(work / "fetch", repository=receiver,
                                                                                   **options).resume())
                assert fetched.id == initial.id and body["piece_body_received"] > 0
                assert fetched.tag_name is None and local.id == original and not receiver.refs.tags
                receiver.refs.tags["adopted"] = fetched
                assert receiver.refs.tags["adopted"].tag_name == "adopted"
                pulled, _ = call("pull", lambda: incoming.pull(local))
                assert pulled.id == initial.id and local["payload"].value == bytes(range(256)) * 8
                inventory, _ = call("fetch-all", incoming.fetch)
                assert set(inventory["heads"]) == {"main"} and set(inventory["tags"]) == {"v0"}
                complete, _ = call("all-remotes-fetch", lambda: receiver.remotes.fetch(**options))
                assert set(complete) == {"origin"} and set(complete["origin"]["tags"]) == {"v0"}

            _, deleted_tag = call("guarded-tag-delete", lambda: origin.refs.tags.__delitem__("v0"))
            assert deleted_tag["piece_body_sent"] == deleted_tag["piece_body_received"] == 0
            assert source.refs.tags["v0"].id == source.refs.remotes["origin"].tags["v0"].id == initial.id
            call("deleted-tag-absent", lambda: origin.refs.tags["v0"].fetch(), dml.NotFoundError)
            result, tag_receipt = call("receipt-after-tag-delete", tag_operation.lookup)
            assert result == initial.id and tag_receipt["piece_body_sent"] == tag_receipt["piece_body_received"] == 0
            assert origin.refs.heads["main"].fetch().id == initial.id

            # Guarded non-fast-forward force uses ONLY the tracked lease and
            # still traverses real native/SDK publication and receipt bytes.
            source.refs.heads["fork"] = initial
            divergent = author(source.refs.heads["fork"], "forked", 7)
            author(head, "ahead", 8)
            call("normal-ahead-push", lambda: origin.push(head))
            del source.refs.heads["main"]
            source.refs.heads["main"] = divergent
            head = source.refs.heads["main"]
            call("nonff-rejected", lambda: origin.push(head), dml.ConflictError)
            forced = origin.prepare(head, force=True, state=work / "forced", operation_id="public-forced")
            forced_result, _ = call("force-with-tracking-lease", forced.resume)
            assert forced_result.id == divergent.id
            info, _ = call("force-receipt-inspect", lambda: origin.receipts.inspect("public-forced"))
            assert info.updates[0].op == "force_put" and type(info.created_at) is int and info.created_at > 0
            removed, _ = call("age-prune-no-expired", lambda: origin.receipts.prune_older_than("36500d"))
            assert removed == 0
            call("force-receipt-prune", lambda: origin.receipts.prune("public-forced", expected=info.token))
            call("expired-force-lookup", forced.lookup, dml.NotFoundError)

            # Lose the actual final reply only AFTER real remote publication.
            updated = author(head, "changed", 2)
            source.refs.heads["lost"] = head
            lost = source.refs.heads["lost"]
            pending = origin.prepare(lost, state=work / "lost", operation_id="public-lost-final")
            lose_ack()
            error, _ = call("lost-final-ack", pending.resume, dml.OutcomeUnknownError)
            assert error.operation is pending and not pending.remote_acknowledged
            assert "lost" not in source.refs.remotes["origin"].heads
            shutil.rmtree(pending.state_path / "data")
            recovered, lookup = call("payload-free-lookup", lambda: dml.SyncOperation.load(pending.state_path, **options).lookup())
            assert recovered == updated.id and lookup["piece_body_sent"] == lookup["piece_body_received"] == 0
            result, historical = call("historical-explicit-resume", lambda: pending.resume())
            assert result.id == updated.id and pending.remote_acknowledged
            assert historical["piece_body_sent"] == historical["piece_body_received"] == 0
            assert source.refs.remotes["origin"].heads["lost"].id == updated.id
            call("guarded-head-delete", lambda: origin.refs.heads.__delitem__("lost"))
            assert source.refs.remotes["origin"].heads["lost"].id == updated.id
            result, last = call("receipt-after-head-delete", pending.lookup)
            assert result == updated.id and last["piece_body_sent"] == last["piece_body_received"] == 0
            # M3: actual native/OpenSSH and SDK/SigV4 atomic mixed-root batches.
            source.refs.heads["batch-one"] = head
            source.refs.heads["batch-two"] = head
            one, two = source.refs.heads["batch-one"], source.refs.heads["batch-two"]
            first = author(one, "batch-one", 101)
            second = author(two, "batch-two", 102)
            source.refs.tags["batch-tag"] = one
            atomic = origin.prepare([one, two, source.refs.tags["batch-tag"]], state=work / "atomic", operation_id="public-atomic")
            result, _ = call("atomic-mixed-push", atomic.resume)
            assert result["heads"]["batch-one"].id == first.id and result["heads"]["batch-two"].id == second.id
            assert result["tags"]["batch-tag"].id == first.id
            info, _ = call("atomic-receipt", lambda: origin.receipts.inspect("public-atomic"))
            assert len(info.updates) == 3
            author(one, "batch-conflict", 103)
            call("atomic-tag-conflict-rollback", lambda: origin.push([one, source.refs.tags["batch-tag"]]), dml.ConflictError)
            assert source.refs.remotes["origin"].heads["batch-one"].id == first.id
            result, _ = call("atomic-conflict-tip-unchanged", lambda: origin.refs.heads["batch-one"].fetch())
            assert result.id == first.id
            with dml.open(work / "atomic-receiver", create=True) as receiver:
                receiver.remotes["origin"] = descriptor
                unchanged = receiver.refs.heads["main"].id
                inventory, _ = call("atomic-all-fetch", lambda: receiver.remotes["origin"].with_options(**options).fetch())
                assert inventory["heads"]["batch-one"].id == first.id
                assert inventory["heads"]["batch-two"].id == second.id
                assert inventory["tags"]["batch-tag"].id == first.id
                assert receiver.refs.heads["main"].id == unchanged and not receiver.refs.tags
            call("atomic-delete-head-and-tag", lambda: origin.update(delete=[origin.refs.heads["batch-two"], origin.refs.tags["batch-tag"]]))
            assert source.refs.remotes["origin"].heads["batch-two"].id == second.id
            assert source.refs.remotes["origin"].tags["batch-tag"].id == first.id
            inventory, _ = call("atomic-deleted-inventory", origin.fetch)
            assert "batch-two" not in inventory["heads"] and "batch-tag" not in inventory["tags"]
            source.refs.heads["batch-lost"] = one
            batch_lost = source.refs.heads["batch-lost"]
            uncertain = origin.prepare([one, batch_lost], state=work / "atomic-lost", operation_id="public-atomic-lost")
            old_one = source.refs.remotes["origin"].heads["batch-one"].id
            lose_ack()
            call("atomic-lost-reply", uncertain.resume, dml.OutcomeUnknownError)
            assert not uncertain.remote_acknowledged
            assert source.refs.remotes["origin"].heads["batch-one"].id == old_one
            assert "batch-lost" not in source.refs.remotes["origin"].heads
            shutil.rmtree(uncertain.state_path / "data")
            historical, no_body = call("atomic-payload-free-lookup", uncertain.lookup)
            assert historical["heads"]["batch-one"] == one.id and historical["heads"]["batch-lost"] == batch_lost.id
            assert no_body["piece_body_sent"] == no_body["piece_body_received"] == 0
            call("atomic-explicit-recover", uncertain.resume)
            assert source.refs.remotes["origin"].heads["batch-one"].id == one.id
            assert source.refs.remotes["origin"].heads["batch-lost"].id == batch_lost.id
            old_one, old_lost = one.id, batch_lost.id
            author(one, "close-one", 104)
            author(batch_lost, "close-two", 105)
            closing = origin.prepare([one, batch_lost], state=work / "atomic-close", operation_id="public-atomic-close")
            lose_close()
            call("atomic-failed-close", closing.resume, dml.OutcomeUnknownError)
            assert not closing.remote_acknowledged
            assert source.refs.remotes["origin"].heads["batch-one"].id == old_one
            assert source.refs.remotes["origin"].heads["batch-lost"].id == old_lost
            call("atomic-close-explicit-recover", closing.resume)
            assert closing.remote_acknowledged

            inspected, _ = call("porcelain-gc-inspect", origin.gc_inspect)
            assert isinstance(inspected, dml.GcReport)
            if backend == "ssh":
                assert inspected.clean and inspected.report.clean
                collected, _ = call("porcelain-native-gc", origin.gc)
                staged, _ = call("porcelain-staging-inspect", origin.staging.inspect)
                assert staged.cleanup_allowed
                removed, _ = call("porcelain-staging-cleanup", lambda: origin.staging.cleanup(expected=staged.token))
                assert removed.removed_files >= 0
            else:
                assert inspected.collectible and inspected.live.count > 0
                collected, _ = call("porcelain-cas-gc", lambda: origin.gc(expected=inspected.token, quiescent=True))
                call("porcelain-cas-staging-rejected", origin.staging.inspect, dml.UnsupportedProfileError)
            assert collected.removed >= 0
            receipts, _ = call("porcelain-receipt-list", origin.receipts.list)
            assert receipts and all(isinstance(info, dml.ReceiptInfo) for info in receipts)
            assert source.check().clean and source.stats().heads > 0
            assert head.commit.history(limit=1)[0].id == head.id
            inspected_state, _ = call("caller-state-inspect", lambda: dml.inspect_state(closing.state_path))
            assert isinstance(inspected_state, dml.StateReport)
            call("completed-state-discard", closing.discard)
            assert not closing.state_path.exists()
            source.refs.heads["discard-selected"] = head
            discard = origin.prepare(source.refs.heads["discard-selected"], state=work / "discard")
            call("unresolved-discard-rejected", discard.discard, dml.InvalidStateError)
            call("explicit-unresolved-discard", lambda: discard.discard(allow_unresolved=True))
            assert not discard.state_path.exists()
            selected_id = updated.id
        # Metadata-only recovery remains valid after local/source retirement.
        shutil.rmtree(source_path)
        result, last = call("lookup-without-local-source", lambda: dml.SyncOperation.load(work / "lost", **options).lookup())
        assert result == selected_id and last["piece_body_sent"] == last["piece_body_received"] == 0
    (work / "report.json").write_text(json.dumps({"backend": backend, "checks": len(rows), "rows": rows}, indent=2) + "\n")
    return {"backend": backend, "checks": len(rows), "rows": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("evidence", type=Path)
    parser.add_argument("--backend", choices=("ssh", "s3", "all"), default="all")
    parser.add_argument("--dml", type=Path, default=Path(shutil.which("dml") or "dml"))
    parser.add_argument("--sshd", type=Path, default=Path("/usr/sbin/sshd"))
    parser.add_argument("--s3-adapter", type=Path)
    args = parser.parse_args()
    # Installed provenance, not a PYTHONPATH/source-tree substitute.
    assert "site-packages" in Path(dml.__file__).parts, dml.__file__
    assert not os.environ.get("PYTHONPATH"), "unset PYTHONPATH for installed evidence"
    args.evidence = args.evidence.resolve()
    args.evidence.mkdir()
    results = [exercise(args.evidence / backend, args, backend) for backend in
               (("ssh", "s3") if args.backend == "all" else (args.backend,))]
    (args.evidence / "report.json").write_text(json.dumps(results, indent=2) + "\n")
    print(f"Actual installed public porcelain: {sum(row['checks'] for row in results)} checks passed")


if __name__ == "__main__":
    main()
