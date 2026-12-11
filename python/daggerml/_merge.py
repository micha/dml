"""Shared guarded, bounded genuine-LCA merge engine; caller owns one writer."""

from dataclasses import dataclass

from . import core
from ._porcelain_errors import ConflictError, IntegrityError, InvalidArgumentError, MergeConflictError


# Total union-closure limits, not recursion-depth limits or configurable fault state.
_MERGE_MAX_COMMITS = 100_000
_MERGE_MAX_EDGES = 1_000_000
_MERGE_GRAPH_ERRORS = frozenset({
    "not_found", "invalid_header", "invalid_bounds", "invalid_kind",
    "invalid_payload", "invalid_utf8", "unsupported_schema", "integrity_error",
})


@dataclass(frozen=True)
class MergeResult:
    outcome: str
    old: bytes
    new: bytes
    parents: tuple[bytes, ...]


def _merge_integrity(error):
    status, native_code, detail = error.args
    return IntegrityError(detail, status=status, native_code=native_code)


def _guard(tx, name, expected):
    try:
        actual = core.txn_ref_get(tx, name)
    except core.Error as error:
        if error.args[0] in _MERGE_GRAPH_ERRORS:
            # Get dereferences the tip. Raw rows distinguish stale/deleted refs
            # even after a rival moves to damage; unreadable namespaces fail closed.
            if dict(core.txn_ref_list(tx)).get(name) != expected:
                raise ConflictError("branch was deleted or moved") from error
            raise _merge_integrity(error) from error
        raise
    if actual != expected:
        raise ConflictError("branch moved since it was observed")


def _commit_graph(tx, roots):
    """Validate the complete union parent closure with bounded iterative DFS."""
    graph, colors, edges = {}, {}, 0
    try:
        for root in roots:
            pending = [(root, False)]
            while pending:
                identifier, leaving = pending.pop()
                if leaving:
                    colors[identifier] = 2
                    continue
                color = colors.get(identifier, 0)
                if color == 2:
                    continue
                if color == 1:
                    raise IntegrityError("cycle in merge commit graph")
                if len(graph) >= _MERGE_MAX_COMMITS:
                    raise IntegrityError("merge commit graph exceeds commit limit")
                view, _, count = core.object_decode(
                    core.txn_get_object(tx, core.REC_COMMIT, identifier))
                if core.object_view_info(view)[0] != core.REC_COMMIT:
                    raise IntegrityError("merge graph contains a non-commit record")
                if count > _MERGE_MAX_EDGES - edges:
                    raise IntegrityError("merge commit graph exceeds parent-edge limit")
                parents = tuple(core.object_view_parent(view, i) for i in range(count))
                edges += count
                graph[identifier] = parents
                colors[identifier] = 1
                pending.append((identifier, True))
                pending.extend((parent, False) for parent in reversed(parents))
    except core.Error as error:
        if error.args[0] in _MERGE_GRAPH_ERRORS:
            raise _merge_integrity(error) from error
        raise
    return graph


def _ancestor_ids(graph, root):
    seen, pending = {root}, [root]
    while pending:
        for parent in graph[pending.pop()]:
            if parent not in seen:
                seen.add(parent)
                pending.append(parent)
    return seen


def _lowest_common_ancestors(graph, ours, theirs):
    common = _ancestor_ids(graph, ours) & _ancestor_ids(graph, theirs)
    # Common ancestors are downward-closed; removing their direct parents
    # removes exactly the non-lowest candidates in one linear graph pass.
    return common - {parent for identifier in common for parent in graph[identifier]}


def _merge_trees(bases, ours, theirs, *, strict):
    if strict and len(bases) != 1:
        raise MergeConflictError("merge requires exactly one lowest common ancestor")
    if not bases:
        return {**theirs, **ours}
    names = ours.keys() | theirs.keys()
    for base in bases:
        names.update(base)
    merged = {}
    for name in sorted(names):
        left, right = ours.get(name), theirs.get(name)
        if strict:
            before = bases[0].get(name)
            if left == right or right == before:
                selected = left
            elif left == before:
                selected = right
            else:
                raise MergeConflictError(f"conflicting edits to DAG {name!r}")
        else:
            selected = right if all(base.get(name) == left for base in bases) else left
        if selected is not None:
            merged[name] = selected
    return merged


def _tree(tx, identifier):
    _, tree, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, identifier))
    view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_TREE, tree))
    return {name.decode("ascii"): dag for dag, name in
            (core.object_view_entry(view, i) for i in range(count))}


def merge(tx, name, ours, theirs, *, ff_only=False, strict=False):
    """Compare exact pinned destination, validate both closures, then publish.

    The result is provisional until the caller commits its native transaction.
    No source/ref refresh, retry, endpoint IO or Python handle mutation occurs.
    """
    if type(ff_only) is not bool or type(strict) is not bool:
        raise InvalidArgumentError("ff_only and strict must be bool")
    try:
        _guard(tx, name, ours)
        graph = _commit_graph(tx, (ours, theirs))
        if theirs in _ancestor_ids(graph, ours):
            return MergeResult("noop", ours, ours, graph[ours])
        if ours in _ancestor_ids(graph, theirs):
            core.txn_ref_update(tx, name, theirs)
            return MergeResult("fast_forward", ours, theirs, graph[theirs])
        if ff_only:
            raise MergeConflictError("diverged history cannot fast-forward")
        base_ids = _lowest_common_ancestors(graph, ours, theirs)
        if strict and len(base_ids) != 1:
            raise MergeConflictError("merge requires exactly one lowest common ancestor")
        bases = [_tree(tx, identifier) for identifier in sorted(base_ids)]
        entries = _merge_trees(bases, _tree(tx, ours), _tree(tx, theirs), strict=strict)
        tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE,
            *(field for entry, dag in entries.items() for field in (entry.encode("ascii"), dag))))
        new = core.txn_put_object(tx, core.REC_COMMIT,
                                 core.object_encode(core.REC_COMMIT, tree, ours, theirs))
        core.txn_ref_update(tx, name, new)
        return MergeResult("merged", ours, new, (ours, theirs))
    except core.Error as error:
        if error.args[0] in _MERGE_GRAPH_ERRORS:
            raise _merge_integrity(error) from error
        raise
