"""Observe public M5 descriptor workflows; independent Quint rules own verdicts."""

import argparse
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import daggerml as dml
from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

MODES = (
    "lookup", "options", "options_retarget", "retarget", "delete", "retarget_prune", "delete_prune", "omit_head", "omit_tag",
    "stale_head", "stale_tag", "stale_definition_delete", "stale_definition_retarget",
    "stale_definition_with_prunes", "missing_definition", "value_aba", "mapping_pop",
    "mapping_pop_active", "mapping_del_active", "orphan_create", "malformed_width_delete",
    "malformed_suffix_retarget", "damaged_orphan_create_width", "damaged_orphan_create_suffix",
    "stored_noncanonical", "stored_reserved",
)
TRACKED = frozenset(("retarget_prune", "delete_prune", "omit_head", "omit_tag", "stale_head", "stale_tag", "stale_definition_with_prunes",
                     "mapping_pop_active", "mapping_del_active", "malformed_width_delete",
                     "malformed_suffix_retarget"))
MARKER = "secret-external-only"


def status(call):
    try:
        call()
        return "ok"
    except dml.DmlError as error:
        return error.status


def raw(scanner, path):
    result = subprocess.run([scanner, path], check=True, capture_output=True, text=True)
    return [line.split() for line in result.stdout.splitlines()]


def data(descriptor):
    return json.dumps(descriptor.target, sort_keys=True, ensure_ascii=True, separators=(",", ":")).encode().hex()


def observe(mode, path, scanner):
    result = {"op": mode, "args": [], "status": "", "beforeRaw": [], "afterRaw": [],
              "pinBefore": "", "pinAfter": "", "current": "", "selectors": [], "surface": [],
              "options": "", "oldOptions": "", "markerInRepr": -1, "damage": [], "extra": ""}
    repo = dml.open(path, create=True)
    try:
        root = repo.refs.heads["main"].commit
        repo.refs.tags["local"] = root
        with repo._transaction(write=True) as tx:
            _, tree, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, root.id))
            child = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, root.id))
        one, two = dml.SshRemote(host="one"), dml.SshRemote(host="two")
        repo.remotes["origin"] = one
        repo.remotes["origin2"] = two
        origin = repo.remotes["origin"]
        result["pinBefore"] = data(origin.target)
        with repo._transaction(write=True) as tx:
            for fn in (core.txn_tracking_ref_advance_expected, core.txn_tracking_tag_advance_expected):
                fn(tx, b"origin2", b"same", root.id, None)
                if mode in TRACKED:
                    tip = child if (mode == "stale_head" and fn is core.txn_tracking_ref_advance_expected or
                                    mode == "stale_tag" and fn is core.txn_tracking_tag_advance_expected) else root.id
                    fn(tx, b"origin", b"same", tip, None)
        expected = [("same", root)]
        if mode.startswith("stale_definition"):
            # A separate committed writer changes the definition after capture.
            if mode == "stale_definition_with_prunes":
                origin.retarget(two, expected_tracking=expected, expected_tracking_tags=expected)
                with repo._transaction(write=True) as tx:
                    core.txn_tracking_ref_advance_expected(tx, b"origin", b"same", root.id, None)
                    core.txn_tracking_tag_advance_expected(tx, b"origin", b"same", root.id, None)
            else:
                origin.retarget(two)
        elif mode == "missing_definition":
            origin.delete()
        elif mode == "value_aba":
            origin.retarget(two).retarget(one)
        elif mode == "orphan_create" or mode.startswith("damaged_orphan_create"):
            origin.delete()
            with repo._transaction(write=True) as tx:
                core.txn_tracking_ref_advance_expected(tx, b"origin", b"same", root.id, None)
                core.txn_tracking_tag_advance_expected(tx, b"origin", b"same", root.id, None)
        elif mode.startswith("stored_"):
            origin.delete()
            backend = b"custom" if mode == "stored_reserved" else b"ssh"
            target = b'{"piece_budget":1}' if mode == "stored_reserved" else b'{"host": "one"}'
            with repo._transaction(write=True) as tx:
                core.txn_remote_create(tx, b"origin", backend, target)
        if mode.startswith("malformed_") or mode.startswith("damaged_orphan_create"):
            shape = "width" if "width" in mode else "suffix"
            repo.close()
            subprocess.run([scanner, "--damage-descriptor-tracking", path, shape], check=True)
            repo = dml.open(path)
            root = repo.refs.heads["main"].commit
            expected = [("same", root)]
            origin = repo.remotes["origin"] if mode.startswith("malformed_") else origin
            key = b"refs/remotes/origin/tags/same" + (b"/extra" if shape == "suffix" else b"")
            result["damage"] = [key.hex(), (b"short" if shape == "width" else bytes(16)).hex()]
        result["beforeRaw"] = raw(scanner, path)
        if mode == "lookup":
            def action():
                selected = repo.remotes["origin"]
                head, tag = selected.refs.heads["same"], selected.refs.tags["same"]
                result["selectors"] = [head.kind, head.name, head.remote.name, tag.kind, tag.name, tag.remote.name]
                result["surface"] = [f"{name}:{int(hasattr(value, name))}" for value in
                    (repo.remotes, selected, head, tag) for name in ("push", "fetch", "pull", "prepare")]
            result["status"] = status(action)
        elif mode in ("options", "options_retarget"):
            def action():
                supplied = {"credentials": {"token": [MARKER]}}
                configured = origin.with_options(timeout=3, piece_budget=0, runtime_options=supplied)
                supplied["credentials"]["token"][0] = "changed"
                copied = configured.options
                copied["runtime_options"].clear()
                result["oldOptions"] = json.dumps(configured.options, sort_keys=True, separators=(",", ":")).encode().hex()
                changed = (configured.retarget(two) if mode == "options_retarget" else
                           configured.with_options(timeout=None, runtime_options={"workers": 2}))
                result["options"] = json.dumps(changed.options, sort_keys=True, separators=(",", ":")).encode().hex()
                result["markerInRepr"] = repr((configured, configured.target, configured.refs.tags["same"])).find(MARKER)
            result["status"] = status(action)
        elif mode in ("stored_noncanonical", "stored_reserved"):
            result["status"] = status(lambda: repo.remotes["origin"])
        elif mode in ("orphan_create", "damaged_orphan_create_width", "damaged_orphan_create_suffix"):
            result["status"] = status(lambda: repo.remotes.__setitem__("origin", one))
        elif mode in ("mapping_pop", "mapping_pop_active"):
            result["status"] = status(lambda: repo.remotes.pop("origin"))
        elif mode == "mapping_del_active":
            result["status"] = status(lambda: repo.remotes.__delitem__("origin"))
        else:
            options = {}
            if mode in TRACKED:
                options = {"expected_tracking": expected, "expected_tracking_tags": expected}
            if mode == "omit_head":
                options.pop("expected_tracking")
            elif mode in ("omit_tag", "malformed_width_delete", "malformed_suffix_retarget"):
                options.pop("expected_tracking_tags")
            if mode in ("delete", "delete_prune", "value_aba", "missing_definition", "stale_definition_delete", "malformed_width_delete"):
                result["status"] = status(lambda: origin.delete(**options))
            else:
                result["status"] = status(lambda: origin.retarget(two, **options))
        result["afterRaw"] = raw(scanner, path)
        if origin is not None:
            result["pinAfter"] = data(origin.target)
        # Observe current bytes natively so malformed helper targets remain visible.
        with repo._transaction() as tx:
            try:
                _, target = core.txn_remote_get(tx, b"origin")
                result["current"] = target.hex()
            except core.Error as error:
                if error.args[0] != "not_found":
                    raise
        return result
    finally:
        repo.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-remote-descriptors-") as tmp:
        directory = Path(tmp).resolve()
        rows = [observe(mode, directory / f"case-{index:02d}", args.scanner.absolute())
                for index, mode in enumerate(MODES)]
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": mode, "args": []} for mode in MODES]], observations, verdicts)
    print(f"{len(MODES)} public M5 descriptor workflows accepted by Quint")


if __name__ == "__main__":
    main()
