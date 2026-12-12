"""Observe public maintenance results; independent Quint rules own verdicts."""

import argparse
from dataclasses import fields, FrozenInstanceError
import json
from pathlib import Path
from tempfile import TemporaryDirectory

import daggerml as dml
from daggerml import core, _incremental_sync as sync
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def workflow(work):
    local, peer = work / "local", work / "peer"
    with dml.open(peer, create=True, default_branch=None):
        pass
    rows = []
    with dml.open(local, create=True) as repo:
        main = repo.refs.heads["main"]
        root = main.id
        # Known native fixture: one empty tree, one rooted commit, one loose datum.
        with repo._transaction(write=True) as tx:
            core.txn_put_datum(tx, core.datum_encode(core.DATUM_BYTES, b"loose"))
        repo.remotes["origin"] = dml.FilesystemRemote(str(peer))
        origin = repo.remotes["origin"]

        def observe(label, call):
            before = (local / "data.mdb").read_bytes(), (peer / "data.mdb").read_bytes()
            status, result = "", None
            try:
                result = call()
            except dml.DmlError as error:
                status = error.status
            row = {"label": label, "status": status, "typed": True, "frozen": True,
                   "nativeSame": before == ((local / "data.mdb").read_bytes(), (peer / "data.mdb").read_bytes()),
                   "rootSame": repo.refs.heads["main"].id == root,
                   "objects": -1, "unreachable": -1, "removed": -1,
                   "count": -1, "clean": False}
            if isinstance(result, dml.RepoStats):
                row.update(typed=len(fields(result)) == 25,
                           objects=result.datums + result.nodes + result.dags + result.trees + result.commits)
            elif isinstance(result, dml.IntegrityReport):
                row.update(clean=result.clean, objects=result.reachable_objects,
                           unreachable=result.intact_unreachable_objects)
            elif isinstance(result, dml.GcReport):
                row.update(clean=result.clean is True, removed=result.removed if result.removed is not None else -1,
                           objects=result.stats.commits + result.stats.trees if result.stats else -1)
            elif isinstance(result, dml.StagingReport):
                row.update(count=result.pieces.count + result.manifests.count)
            elif hasattr(result, "removed_files"):
                row.update(removed=result.removed_files)
            elif isinstance(result, dml.ReceiptInfo):
                row.update(count=int(result.updates[0].target == root.hex() and result.roots == (root.hex(),)
                                     and len(bytes.fromhex(result.token)) > 32))
            elif type(result) is int:
                row.update(removed=result)
            elif type(result) is tuple:
                row.update(count=len(result), typed=all(isinstance(item, dml.Commit) for item in result))
            elif type(result) is list:
                row.update(count=len(result), typed=all(isinstance(item, dml.ReceiptInfo) for item in result))
            if result is not None and hasattr(result, "__dataclass_fields__"):
                try:
                    setattr(result, next(iter(result.__dataclass_fields__)), None)
                except FrozenInstanceError:
                    pass
                else:
                    row["frozen"] = False
            rows.append(row)
            return result

        observe("stats-before", repo.stats)
        observe("check-before", lambda: repo.check(include_unreachable=True))
        observe("history", lambda: repo.log(main, all_parents=True))
        observe("gc", repo.gc)
        observe("stats-after", repo.stats)
        observe("check-after", repo.check)
        observe("compact", lambda: repo.compact(work / "copy"))
        with dml.open(work / "copy", read_only=True) as copy:
            observe("compact-check", copy.check)
        origin.prepare(main, state=work / "state", operation_id="receipt").resume()
        observe("receipts-list", origin.receipts.list)
        info = observe("receipt-inspect", lambda: origin.receipts.inspect("receipt"))
        observe("receipt-prune", lambda: origin.receipts.prune("receipt", expected=info.token))
        observe("receipts-empty", origin.receipts.list)
        observe("remote-gc-inspect", origin.gc_inspect)
        observe("remote-gc", origin.gc)
        # Sync creates exactly the tree and commit frames plus their manifest.
        sync.LocalEndpoint(peer).select("main", root.hex())
        report = observe("staging-inspect", origin.staging.inspect)
        observe("staging-not-quiescent", lambda: origin.staging.cleanup(expected=report.token, quiescent=False))
        observe("staging-cleanup", lambda: origin.staging.cleanup(expected=report.token))
        observe("staging-stale-token", lambda: origin.staging.cleanup(expected=report.token))
        observe("staging-empty", origin.staging.inspect)
    return [{"attempts": rows}]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.rules = args.rules.absolute()
    with TemporaryDirectory(prefix="dml-m5-porcelain-maintenance-") as temporary:
        work = Path(temporary).resolve()
        observations = workflow(work)
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules, work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observations[0]["attempts"]]], observations, verdicts)
    print("M5 public maintenance: 19 observations accepted by Quint")


if __name__ == "__main__":
    main()
