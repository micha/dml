# Atomic batches and guarded force push

Publish related refs together, then replace a diverged head only with the exact
lease already recorded in local tracking. This lesson uses temporary filesystem
repositories; the [sync contract](../docs/spec/python.md#guarded-synchronization-porcelain)
also covers SSH and executable/CAS endpoints.

```python
from pathlib import Path
from tempfile import TemporaryDirectory
import daggerml as dml

with TemporaryDirectory() as directory:
    base = Path(directory).resolve()
    with dml.open(base / "remote", create=True, default_branch=None):
        pass
    with dml.open(base / "local", create=True) as repo:
        repo.remotes["origin"] = dml.FilesystemRemote(str(base / "remote"))
        origin = repo.remotes["origin"]
        main = repo.refs.heads["main"]
        repo.refs.heads["fork"] = main
        with main.dag("answer") as dag:
            dag.commit(42)
        repo.refs.tags["release"] = main
        release = repo.refs.tags["release"]

        # One operation, one receipt, all remote guards checked atomically.
        operation = origin.prepare([main, release], state=base / "batch")
        result = operation.resume()
        assert result["heads"]["main"].id == main.id
        assert result["tags"]["release"].id == release.id
        assert len(origin.receipts.inspect(operation.operation_id).updates) == 2
        operation.discard()  # Explicit caller-state cleanup after completion.

        # Build a different history. Force relaxes ancestry, not the tracked lease.
        fork = repo.refs.heads["fork"]
        with fork.dag("answer") as dag:
            dag.commit(99)
        del repo.refs.heads["main"]
        repo.refs.heads["main"] = fork
        main = repo.refs.heads["main"]
        origin.push(main, force=True)
        assert repo.refs.remotes["origin"].heads["main"].id == fork.id

        # A mixed create/delete batch preserves local tracking observations.
        repo.refs.heads["side"] = main
        origin.update(push=[repo.refs.heads["side"]],
                      delete=[origin.refs.tags["release"]])
        assert repo.refs.remotes["origin"].tags["release"].id == release.id
```

A stale lease rejects the entire batch. Tags are create-only, never forceable.
Packed CAS uses one original-ETag metadata CAS for refs, receipt and configured
TTL; native repositories use one writer transaction. Receipt IDs describe the
historical operation, not object retention roots. A later repack/GC may remove
unreferenced payload while exact receipt lookup still succeeds.
An unknown publication outcome requires explicit inspection/recovery, not a new
operation ID or an automatic retry. Continue with
[maintenance and caller-state cleanup](10-maintenance-and-state.md).
