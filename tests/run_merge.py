"""Single-call native merge observations; Quint owns expected outcomes and effects."""
import argparse
import gc
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def observe(directory):
    attempts, names = [], {}

    def call(label, function, *args):
        status, value, result = "ok", "", None
        try:
            result = function(*args)
            if isinstance(result, dict):
                value = "|".join((result["outcome"], names[result["old"]], names[result["new"]],
                                  ",".join(names[p] for p in result["parents"]),
                                  ",".join(names[b] for b in result["bases"])))
            elif isinstance(result, bytes):
                value = names[result]
        except core.Error as error:
            status = error.args[0]
            value = getattr(error, "cause", "")
        except (TypeError, ValueError, OverflowError, RuntimeError) as error:
            status = type(error).__name__
        attempts.append(dict(label=label, status=status, value=value))
        return result

    repo = core.repo_open(str(directory / "repo"), True)
    tx = core.txn_begin(repo, core.TXN_WRITE)
    trees = {}
    for label, entry, number in (("empty", None, 0), ("a", b"a", 1), ("b", b"b", 2)):
        fields = ()
        if entry is not None:
            datum = core.txn_put_datum(tx, core.datum_encode(core.DATUM_I64, number))
            node = core.txn_put_object(tx, core.REC_NODE,
                                      core.object_encode(core.REC_NODE, core.NODE_LITERAL, datum))
            dag = core.txn_put_object(tx, core.REC_DAG, core.object_encode(core.REC_DAG, node, b"v", node))
            fields = (entry, dag)
            trees[label + "_dag"] = dag
        trees[label] = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE, *fields))
    trees["both"] = core.txn_put_object(tx, core.REC_TREE,
        core.object_encode(core.REC_TREE, b"a", trees["a_dag"], b"b", trees["b_dag"]))
    ids = {}
    for label, tree, parents in (("root", "empty", ()), ("left", "a", ("root",)),
                                 ("right", "b", ("root",)), ("unrelated", "a", ()),
                                 ("joined", "both", ("left", "right"))):
        ids[label] = core.txn_put_object(tx, core.REC_COMMIT,
            core.object_encode(core.REC_COMMIT, trees[tree], *(ids[p] for p in parents)))
        names[ids[label]] = label
    for name, source in (("noop", "left"), ("ff", "root"), ("merge", "left"),
                         ("strict", "left"), ("stale", "root"), ("stale-noop", "root")):
        core.txn_ref_create(tx, name.encode(), ids[source])
    core.txn_ref_update_expected(tx, core.REF_INDEX, b"index", ids["root"], None)
    core.txn_commit(tx)

    tx = core.txn_begin(repo, core.TXN_READ)
    plans = {}
    for name, old, target, ff, strict in (("noop", "left", "root", False, False),
                                        ("ff", "root", "left", True, True),
                                        ("merge", "left", "right", False, False),
                                        ("strict", "left", "right", False, True),
                                        ("stale-noop", "root", "root", False, False)):
        plans[name] = call(name + "-plan", core.merge_plan, tx, core.REF_HEAD, name.encode(),
                           ids[old], ids[target], ff, strict)
        call(name + "-info", core.merge_plan_info, plans[name])
    plans["index"] = call("index-plan", core.merge_plan, tx, core.REF_INDEX, b"index",
                          ids["root"], ids["left"], False, False)
    for label, old, target, ff, strict in (("ff-reject", "left", ids["right"], True, False),
                                         ("strict-unrelated", "left", ids["unrelated"], False, True),
                                         ("missing", "left", bytes(16), False, False),
                                         ("stale-before-missing", "right", bytes(16), False, False)):
        call(label, core.merge_plan, tx, core.REF_HEAD, b"noop", ids[old], target, ff, strict)
    call("bad-flags", core.merge_plan, tx, core.REF_HEAD, b"noop", ids["left"], ids["root"], 1, False)
    call("read-apply", core.merge_apply, tx, plans["ff"])
    call("read-abort", core.txn_abort, tx)
    # No snapshot or repository ownership is retained by the plan.
    call("repo-close", core.repo_close, repo)
    call("detached-info", core.merge_plan_info, plans["merge"])
    repo = core.repo_open(str(directory / "repo"), False)
    for label, operation in (("foreign-info", core.merge_plan_info), ("foreign-close", core.merge_plan_close)):
        worker = Thread(target=call, args=(label, operation, plans["ff"]))
        worker.start()
        worker.join()
    for name in ("noop", "ff", "merge", "strict"):
        tx = core.txn_begin(repo, core.TXN_WRITE)
        call(name + "-apply", core.merge_apply, tx, plans[name])
        call(name + "-commit", core.txn_commit, tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        call(name + "-ref", core.txn_ref_get, tx, name.encode())
        core.txn_abort(tx)
    for name, kind in (("stale-noop", core.REF_HEAD), ("index", core.REF_INDEX)):
        tx = core.txn_begin(repo, core.TXN_WRITE)
        core.txn_ref_update_expected(tx, kind, name.encode(), ids["left"], ids["root"])
        call(name + "-apply", core.merge_apply, tx, plans[name])
        call(name + "-poisoned", core.txn_commit, tx)
        core.txn_abort(tx)
    for name in ("noop", "ff", "merge", "strict", "stale-noop", "index"):
        call(name + "-close", core.merge_plan_close, plans[name])
    call("close-again", core.merge_plan_close, plans["ff"])
    call("closed-info", core.merge_plan_info, plans["ff"])
    call("final-close", core.repo_close, repo)
    plans.clear()
    gc.collect()
    return attempts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--observe-only", action="store_true", help="memory check only, no behavioral verdict")
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-merge-replay-") as directory:
        work = Path(directory).resolve(strict=True)
        attempts = observe(work)
        observations = [dict(attempts=attempts)]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n", encoding="utf-8")
        if not args.observe_only:
            verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
            check_verdicts([[dict(op=a["label"].replace("-", "_"), args=[]) for a in attempts]], observations, verdicts)
    print(f"Native merge: {len(attempts)} observations" +
          (" (memory check only)" if args.observe_only else " accepted by Quint"))


if __name__ == "__main__":
    main()
