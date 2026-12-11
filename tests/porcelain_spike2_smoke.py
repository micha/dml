"""Full Spike 2 public acceptance: M1–M6 together on real owned repositories.

Core-only, self-contained and installed-consumer safe. Earlier milestone smokes
remain separate regressions; this actually exercises the complete public sync
surface rather than relabeling one of those earlier smokes.
"""

from pathlib import Path
import shutil
from tempfile import TemporaryDirectory

import daggerml as dml


def author(head, name, value):
    with head.dag(name) as dag:
        dag["input"] = value
        dag.commit([dag["input"], "accepted"])
    return head.commit


def main():
    checks = 0
    def check(condition):
        nonlocal checks
        assert condition
        checks += 1

    with TemporaryDirectory(prefix="dml-spike2-acceptance-") as temporary:
        base = Path(temporary).resolve()
        endpoint = base / "endpoint"
        with dml.open(endpoint, create=True, default_branch=None):
            pass
        with dml.open(base / "source", create=True) as source:
            head = source.refs.heads["main"]
            root = head.commit
            author(head, "left", {"value": 1})
            source.refs.heads["side"] = root
            side = source.refs.heads["side"]
            author(side, "right", {"value": 2})
            merged = head.merge(side)
            check(len(merged.parents) == 2)
            source.refs.tags["v0"] = merged
            source.refs.tags["same"] = merged
            first, alias = source.refs.tags["v0"], source.refs.tags["same"]
            check(first == alias and first.tag_name == "v0" and alias.tag_name == "same")

            source.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
            origin = source.remotes["origin"]
            # All typed descriptors and options remain offline and immutable.
            descriptors = (dml.SshRemote(host="fixture-peer"),
                           dml.S3Remote(bucket="fixture-bucket", prefix="acceptance", region="us-east-1"),
                           dml.PluginRemote("custom", {"scope": "acceptance"}))
            check([value.backend for value in descriptors] == ["ssh", "s3", "custom"])
            source.remotes["unused"] = descriptors[0]
            unused = source.remotes["unused"].with_options(runtime_options={"secret": "not-persisted"})
            changed = unused.retarget(descriptors[2])
            check(changed.options == {} and unused.target == descriptors[0])
            changed.delete()
            check("unused" not in source.remotes)
            lazy = origin.refs.tags["v0"]
            check(lazy.kind == "tag" and lazy.name == "v0" and lazy.remote == origin)

            local_work = head.dag("local-only-wip")
            local_work["secret"] = "not synchronized"
            check(len(local_work["secret"]._id) == 16)
            local_wip = source.refs.index[local_work.index_name]
            check(list(local_wip) == ["left", "local-only-wip", "right"])
            check(local_wip.parents == (merged,))
            for name in ("left", "right"):
                check(local_wip[name].value == merged[name].value)
                check(local_wip[name].dag._id == merged[name].dag._id)
            operation = origin.prepare(head, state=base / "push", operation_id="acceptance-push", piece_budget=0)
            try:
                operation.resume()
                raise AssertionError("nonempty initial capture did not pause")
            except dml.PausedError as error:
                check(error.operation is operation and operation.state_path.exists())
                check(not operation.remote_acknowledged)
            check("main" not in source.refs.remotes["origin"].heads)
            restored = dml.SyncOperation.load(operation.state_path, repository=source)
            check(restored.resume().id == merged.id and restored.remote_acknowledged)
            check(source.refs.remotes["origin"].heads["main"].id == merged.id)
            shutil.rmtree(operation.state_path / "data")
            check(dml.SyncOperation.load(operation.state_path).lookup() == merged.id)
            for selected in (first, alias):
                result = origin.push(selected)
                check(result.id == merged.id and result.tag_name is None)
            # Equal names/IDs across head/tag namespaces stay independently typed.
            source.refs.tags["main"] = head
            origin.push(source.refs.tags["main"])
            source.refs.heads["old"] = head
            origin.push(source.refs.heads["old"])

            with dml.open(base / "receiver", create=True) as receiver:
                receiver.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
                receiver.remotes["mirror"] = dml.FilesystemRemote(str(endpoint))
                incoming = receiver.remotes["origin"]
                local = receiver.refs.heads["main"]
                check(incoming.refs.heads["main"].fetch(commit=merged.id).id == merged.id)
                tracked_tag = incoming.refs.tags["v0"].fetch()
                check(tracked_tag.id == merged.id and tracked_tag.tag_name is None)
                check(local.id == root.id and not receiver.refs.tags)
                check(not receiver.refs.index)
                receiver.refs.tags["adopted"] = tracked_tag
                receiver.refs.heads["adopted"] = tracked_tag
                check(receiver.refs.tags["adopted"].tag_name == "adopted")
                check(receiver.refs.heads["adopted"].commit.tag_name is None)
                check(incoming.pull(local).id == merged.id)
                inventory = incoming.fetch()
                check(set(inventory["heads"]) == {"main", "old"})
                check(set(inventory["tags"]) == {"v0", "same", "main"})
                check(inventory["heads"]["main"].id == inventory["tags"]["main"].id)
                all_remotes = receiver.remotes.fetch()
                check(set(all_remotes) == {"origin", "mirror"})
                check(set(all_remotes["mirror"]["tags"]) == {"v0", "same", "main"})

                author(local, "conflict", "ours")
                local_before = author(local, "local", 3)
                author(head, "conflict", "theirs")
                remote_after = author(head, "remote", 4)
                origin.push(head)
                try:
                    incoming.pull(local)
                    raise AssertionError("default pull silently merged divergence")
                except dml.MergeConflictError:
                    check(local.id == local_before.id)
                    check(receiver.refs.remotes["origin"].heads["main"].id == remote_after.id)
                try:
                    incoming.pull(local, ff_only=False, strict=True)
                    raise AssertionError("strict pull silently resolved a conflicting DAG name")
                except dml.MergeConflictError:
                    check(local.id == local_before.id)
                    check(receiver.refs.remotes["origin"].heads["main"].id == remote_after.id)
                final = incoming.pull(local, ff_only=False)
                check(tuple(parent.id for parent in final.parents) == (local_before.id, remote_after.id))
                check(local["conflict"].value == ["ours", "accepted"])
                check(incoming.push(local).id == final.id)
                check(local["left"].value == [{"value": 1}, "accepted"])
                check(local["right"].value == [{"value": 2}, "accepted"])
                check(local["local"].value == [3, "accepted"] and local["remote"].value == [4, "accepted"])
                old = receiver.refs.remotes["origin"].heads["old"]
                del incoming.refs.heads["old"]
                check(receiver.refs.remotes["origin"].heads["old"].id == old.id)
                check(receiver.refs.heads["main"].id == final.id)
                # Explicit offline pruning keeps the immutable earlier wrapper.
                receiver.refs.remotes["origin"].heads.delete_expected("old", old)
                check("old" not in receiver.refs.remotes["origin"].heads and old.id == merged.id)
                check(incoming.refs.tags["same"].fetch(commit=first.id).id == merged.id)
                tag = receiver.refs.remotes["origin"].tags["main"]
                del incoming.refs.tags["main"]
                check(receiver.refs.remotes["origin"].tags["main"].id == tag.id)
                check(receiver.refs.heads["main"].id == final.id)
                check(receiver.refs.tags["adopted"].id == merged.id)

            with dml.open(endpoint) as remote:
                check("old" not in remote.refs.heads)
                check("main" not in remote.refs.tags)
                check(remote.refs.tags["v0"].id == merged.id)
                check(len(remote.refs.heads["main"].parents) == 2)
                check(not remote.refs.index)
            check(dml.SyncOperation.load(operation.state_path).lookup() == merged.id)
            check(source.refs.tags.pop("same").tag_name == "same" and alias.tag_name == "same")
            check(local_work.index_name in source.refs.index)
            local_work.abort()
            check(not source.refs.index)

            # Maintenance uses the installed public API, not private fixtures.
            check(isinstance(source.stats(), dml.RepoStats))
            check(source.check(include_unreachable=True).clean)
            check(merged.history(all_parents=True)[0] == merged)
            check(len(source.log(merged, limit=1)) == 1)
            check(source.gc() >= 0)
            source.compact(base / "compact-copy")
            with dml.open(base / "compact-copy", read_only=True) as copy:
                check(copy.check().clean)
                check(copy.refs.heads["main"].id == head.id)
            check(origin.gc_inspect().clean)
            check(origin.gc().removed >= 0)
            inspected = origin.staging.inspect()
            check(inspected.cleanup_allowed)
            check(origin.staging.cleanup(expected=inspected.token).removed_files >= 0)
            receipts = origin.receipts.list()
            check(bool(receipts) and isinstance(receipts[0], dml.ReceiptInfo))
            receipt = receipts[0]
            check(origin.receipts.inspect(receipt.operation_id) == receipt)
            origin.receipts.prune(receipt.operation_id, expected=receipt.token)
            check(source.staging.inspect().cleanup_allowed)
            source.refs.heads["maintenance"] = head
            maintenance = origin.prepare(source.refs.heads["maintenance"], state=base / "maintenance-state")
            try:
                maintenance.discard()
                raise AssertionError("unresolved prepared state discarded")
            except dml.InvalidStateError:
                check(maintenance.state_path.exists())
            maintenance.resume()
            state_report = dml.inspect_state(maintenance.state_path)
            check(isinstance(state_report, dml.StateReport))
            maintenance.discard()
            check(not maintenance.state_path.exists())
        with dml.open(base / "source", read_only=True) as readonly:
            check(readonly.check().clean)
            check(readonly.stats().heads > 0)
            try:
                readonly.gc()
                raise AssertionError("read-only GC mutated repository")
            except dml.InvalidStateError:
                check(True)
    print(f"Full Spike 2 and remote-operations maintenance acceptance: {checks} checks passed")


if __name__ == "__main__":
    main()
