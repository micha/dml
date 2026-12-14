# Maintenance and caller-state cleanup

Inspect before deleting. Native GC, compact copies, receipt pruning, external
staging and caller state have different retention and recovery effects. The
[maintenance](../docs/spec/python.md#maintenance-and-history) and
[state](../docs/spec/python.md#caller-state-inspection-and-cleanup) contracts own
these distinctions.

```python
from pathlib import Path
from tempfile import TemporaryDirectory
import daggerml as dml

with TemporaryDirectory() as directory:
    base = Path(directory).resolve()
    with dml.open(base / "remote", create=True, default_branch=None):
        pass
    with dml.open(base / "local", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("answer") as dag:
            dag.commit(42)
        assert repo.stats().heads == 1
        assert repo.check(include_unreachable=True).clean
        assert main.commit.history()[0].id == main.id
        assert isinstance(repo.gc(), int)  # Atomic logical collection, not compaction.
        repo.compact(base / "copy")
        with dml.open(base / "copy", read_only=True) as copy:
            assert copy.check().clean
            try:
                copy.gc()
            except dml.InvalidStateError:
                pass
            else:
                raise AssertionError("read-only mutation was accepted")

        repo.remotes["origin"] = dml.FilesystemRemote(str(base / "remote"))
        origin = repo.remotes["origin"]
        pending = origin.prepare(main, state=base / "pending")
        report = dml.inspect_state(pending.state_path)
        assert report.entries[0].classification == "paused"
        # No operation is running. Explicitly relinquish this prepared selection.
        pending.discard(allow_unresolved=True)

        done = origin.prepare(main, state=base / "done")
        done.resume()
        report = dml.inspect_state(done.state_path)
        assert report.entries[0].classification == "completed"
        dml.cleanup_state(done.state_path, expected=report.token)

        assert origin.gc_inspect().clean
        assert origin.gc().removed == 0  # Native refs retain their complete history.
        staging = origin.staging.inspect()
        # All staging users are stopped; the token binds this exact scan.
        origin.staging.cleanup(expected=staging.token, quiescent=True)
        receipt = origin.receipts.list()[0]
        origin.receipts.prune(receipt.operation_id, expected=receipt.token)
        assert origin.receipts.list() == []
```

For CLI state administration, inspect with `dml --json state inspect PATH`, then
use `dml state cleanup PATH --expected TOKEN`. Paused/unknown state additionally
requires `--include-unresolved`. Discarding unknown state is not cancellation or
proof that publication failed. Corrupt/foreign entries always block cleanup.

SSH/repository servers must explicitly grant native GC/staging administration;
routine endpoints default to neither. CAS GC instead requires its own inspected
token and quiescence. Every catalogued pack remains live; native and packed CAS
receipts retain acknowledgement metadata, not objects. Prune deliberately; TTL
is opt-in and defaults off. Partial deletion requires reinspection, never a retry
with an old token; an invalidated state envelope needs operator investigation.
