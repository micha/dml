"""Guarded native merge through the public binding and Python porcelain."""

from itertools import product
from pathlib import Path
import tempfile
import sys
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core


def stats(repo):
    with repo._transaction() as tx:
        return core.txn_stats(tx)


def tree_ids(repo, commit):
    with repo._transaction() as tx:
        _, tree, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, commit.id))
        view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_TREE, tree))
        return {name.decode(): dag for dag, name in
                (core.object_view_entry(view, i) for i in range(count))}


def put(head, name, value):
    with head.dag(name) as dag:
        return dag.commit(value)


def native_commit(repo, entries, parents=(), branch=None):
    """Native plumbing permits arbitrary ordered-parent histories, not just merges."""
    with repo._transaction(write=True) as tx:
        tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE,
            *(field for name, dag in entries.items() for field in (name.encode(), dag))))
        identifier = core.txn_put_object(tx, core.REC_COMMIT,
            core.object_encode(core.REC_COMMIT, tree, *(parent.id for parent in parents)))
        if branch is not None:
            core.txn_ref_update(tx, branch.encode(), identifier)
    return dml.Commit(repo, identifier)


class MergeTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.repo = dml.open(Path(self.directory.name) / "repo", create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def fork(self, name="other", source=None):
        self.repo.refs.heads[name] = self.head if source is None else source
        return self.repo.refs.heads[name]

    def assert_clean(self):
        with self.repo._transaction() as tx:
            report = core.txn_check_integrity(tx)
        for field in ("broken_refs", "invalid_entries", "invalid_objects",
                      "broken_reachable_edges", "broken_unreachable_edges", "broken_unreachable_objects"):
            self.assertEqual(report[field], 0, report)

    def test_equal_and_ancestor_noops_write_no_objects_or_refs(self):
        root = self.head.commit
        put(self.head, "x", 1)
        current = self.head.commit
        for target, strict in product((current, self.head, root), (False, True)):
            before = stats(self.repo)
            with patch.object(core, "txn_ref_update_expected", wraps=core.txn_ref_update_expected) as update:
                self.assertIs(self.head.merge(target, strict=strict), current)
                update.assert_not_called()
            after = stats(self.repo)
            # A successful empty write transaction need not preserve physical txn IDs.
            for field in ("entries", "datums", "nodes", "dags", "trees", "commits", "heads"):
                self.assertEqual(after[field], before[field])
            self.assertIs(self.head.commit, current)
        self.assertEqual(self.repo.refs.heads["main"].id, current.id)
        self.assert_clean()

    def test_fast_forward_reuses_commit_and_only_advances_destination_handle(self):
        stale_destination = self.repo.refs.heads["main"]
        other = self.fork()
        tip = put(other, "x", [1, 2])
        before = stats(self.repo)
        result = self.head.merge(other, ff_only=True, strict=True)
        self.assertEqual(result, tip)
        self.assertEqual(self.head.id, tip.id)
        self.assertNotEqual(stale_destination.id, tip.id)
        self.assertEqual(self.head["x"].value, [1, 2])
        self.assertEqual(stats(self.repo)["commits"], before["commits"])
        self.assertEqual(stats(self.repo)["trees"], before["trees"])
        self.assertEqual(self.repo.refs.heads["main"].commit, tip)
        self.assert_clean()

    def test_source_head_is_pinned_not_refreshed_and_may_be_deleted(self):
        other = self.fork()
        pinned = put(other, "x", "pinned")
        source = self.repo.refs.heads["other"]
        put(other, "x", "newer")
        del self.repo.refs.heads["other"]
        self.assertEqual(self.head.merge(source), pinned)
        self.assertEqual(self.head["x"].value, "pinned")

    def test_merge_does_not_reenter_python_graph_tree_or_ref_primitives(self):
        other = self.fork()
        put(self.head, "ours", 1)
        put(other, "theirs", 2)
        # Only native plan/apply calls may inspect history or publish the merge.
        operations = ("txn_get_object", "object_decode", "object_view_parent", "object_view_entry",
                      "object_encode", "txn_put_object", "txn_ref_check_expected", "txn_ref_update_expected")
        from contextlib import ExitStack
        with ExitStack() as stack:
            for name in operations:
                stack.enter_context(patch.object(core, name, side_effect=AssertionError(name)))
            merged = self.head.merge(other)
        self.assertEqual(list(merged), ["ours", "theirs"])

    def test_clean_merge_preserves_exact_dag_ids_and_ordered_parents(self):
        other = self.fork()
        ours = put(self.head, "ours", 1)
        theirs = put(other, "theirs", 2)
        expected = {**tree_ids(self.repo, ours), **tree_ids(self.repo, theirs)}
        before = stats(self.repo)
        merged = self.head.merge(other)
        self.assertEqual(merged.parents, (ours, theirs))
        self.assertEqual(tree_ids(self.repo, merged), expected)
        self.assertEqual(list(merged), ["ours", "theirs"])
        self.assertEqual(merged, self.head.commit)
        self.assertEqual(self.repo.refs.heads["main"].commit, merged)
        self.assertEqual(other.commit, theirs)
        self.assertEqual(stats(self.repo)["commits"], before["commits"] + 1)
        self.assert_clean()

    def test_three_way_all_add_update_delete_identical_cases_in_both_directions(self):
        # None here means absence, not the NULL datum. Each case really diverges
        # via side-only entries, so equal/no-op/FF paths cannot mask Tree logic.
        cases = [(None, None, 1), (None, 1, None), (None, 1, 1),
                 (1, 1, 2), (1, 2, 1), (1, 2, 2),
                 (1, None, 1), (1, 1, None), (1, None, None), (1, 1, 1)]
        root = self.head.commit
        for index, (base, ours, theirs) in enumerate(cases):
            with self.subTest(base=base, ours=ours, theirs=theirs):
                left = self.fork(f"left{index}", root)
                if base is not None:
                    put(left, "x", base)
                right = self.fork(f"right{index}", left)
                for branch, value in ((left, ours), (right, theirs)):
                    if value is None and base is not None:
                        del branch["x"]
                    elif value is not None and value != base:
                        put(branch, "x", value)
                put(left, "left", index)
                put(right, "right", index)
                old_left, old_right = left.commit, right.commit
                expected = theirs if ours == base else ours
                forward = left.merge(old_right, strict=True)
                backward = right.merge(old_left, strict=True)
                self.assertEqual(tree_ids(self.repo, forward), tree_ids(self.repo, backward))
                if expected is None:
                    self.assertNotIn("x", forward)
                else:
                    self.assertEqual(forward["x"].value, expected)
                self.assertEqual(forward.parents, (old_left, old_right))
                self.assertEqual(backward.parents, (old_right, old_left))
        self.assert_clean()

    def test_conflicting_add_update_and_delete_update_roll_back_both_directions(self):
        cases = [(None, 1, 2), (1, 2, 3), (1, None, 2), (1, 2, None)]
        root = self.head.commit
        for index, (base, ours, theirs) in enumerate(cases):
            with self.subTest(base=base, ours=ours, theirs=theirs):
                left = self.fork(f"left{index}", root)
                if base is not None:
                    put(left, "x", base)
                right = self.fork(f"right{index}", left)
                for branch, value in ((left, ours), (right, theirs)):
                    if value is None:
                        del branch["x"]
                    else:
                        put(branch, "x", value)
                for destination, source in ((left, right), (right, left)):
                    old, before = destination.commit, stats(self.repo)
                    with self.assertRaises(dml.MergeConflictError):
                        destination.merge(source, strict=True)
                    self.assertEqual(destination.commit, old)
                    self.assertEqual(stats(self.repo), before)
        self.assert_clean()

    def test_default_unique_base_all_64_identity_cases_over_real_native_trees(self):
        ids = [None]
        for value in (1, 2, 3):
            ids.append(tree_ids(self.repo, put(self.head, "seed", value))["seed"])
        entries = [{}, {}, {}]
        cases = list(product(ids, repeat=3))
        for index, case in enumerate(cases):
            for tree, value in zip(entries, case):
                if value is not None:
                    tree[f"case{index}"] = value
        self.fork()
        base = native_commit(self.repo, entries[0], (self.head.commit,))
        ours = native_commit(self.repo, entries[1], (base,), "main")
        theirs = native_commit(self.repo, entries[2], (base,), "other")
        for destination, source, reverse in (("main", theirs, False), ("other", ours, True)):
            with self.subTest(destination=destination):
                head = self.repo.refs.heads[destination]
                previous = head.commit
                expected = {}
                for index, (base_id, left, right) in enumerate(cases):
                    if reverse:
                        left, right = right, left
                    selected = right if left == base_id else left
                    if selected is not None:
                        expected[f"case{index}"] = selected
                merged = head.merge(source)
                self.assertEqual(tree_ids(self.repo, merged), expected)
                self.assertEqual(merged.parents, (previous, source))
                self.assertEqual(self.repo.refs.heads[destination].commit, merged)
        self.assert_clean()

    def test_unrelated_overlay_preserves_theirs_only_names_and_ours_wins_collisions(self):
        a = tree_ids(self.repo, put(self.head, "seed", 1))["seed"]
        b = tree_ids(self.repo, put(self.head, "seed", 2))["seed"]
        ours_tree = {"same": a, "ours": a}
        theirs_tree = {"same": b, "theirs": b}
        self.fork()
        ours = native_commit(self.repo, ours_tree, branch="main")
        theirs = native_commit(self.repo, theirs_tree, branch="other")
        for destination, source, expected in (
                ("main", theirs, {"same": a, "ours": a, "theirs": b}),
                ("other", ours, {"same": b, "ours": a, "theirs": b})):
            head = self.repo.refs.heads[destination]
            previous = head.commit
            merged = head.merge(source)
            self.assertEqual(tree_ids(self.repo, merged), expected)
            self.assertEqual(merged.parents, (previous, source))
        self.assert_clean()

    def test_crisscross_all_256_identity_cases_use_every_lca_in_both_directions(self):
        ids = [None]
        for value in (1, 2, 3):
            ids.append(tree_ids(self.repo, put(self.head, "seed", value))["seed"])
        entries = [{}, {}, {}, {}]
        cases = list(product(ids, repeat=4))
        for index, case in enumerate(cases):
            for tree, value in zip(entries, case):
                if value is not None:
                    tree[f"case{index}"] = value
        self.fork()
        root = self.head.commit
        a = native_commit(self.repo, entries[0], (root,))
        b = native_commit(self.repo, entries[1], (root,))
        ours = native_commit(self.repo, entries[2], (a, b), "main")
        theirs = native_commit(self.repo, entries[3], (b, a), "other")
        for destination, source, reverse in (("main", theirs, False), ("other", ours, True)):
            with self.subTest(destination=destination):
                head = self.repo.refs.heads[destination]
                previous, before = head.commit, stats(self.repo)
                with self.assertRaises(dml.MergeConflictError):
                    head.merge(source, strict=True)
                self.assertEqual(stats(self.repo), before)
                self.assertEqual(head.commit, previous)
                expected = {}
                for index, (base_a, base_b, left, right) in enumerate(cases):
                    if reverse:
                        left, right = right, left
                    selected = right if left == base_a == base_b else left
                    if selected is not None:
                        expected[f"case{index}"] = selected
                merged = head.merge(source)
                # Includes agreed-base updates/deletes, base disagreements,
                # conflicting additions and absent names, using exact DAG IDs.
                self.assertEqual(tree_ids(self.repo, merged), expected)
                self.assertEqual(merged.parents, (previous, source))
        self.assert_clean()

    def test_divergent_ff_only_is_typed_conflict_and_atomic(self):
        other = self.fork()
        put(self.head, "ours", 1)
        put(other, "theirs", 2)
        before = stats(self.repo)
        for strict in (False, True):
            with self.assertRaises(dml.MergeConflictError) as raised:
                self.head.merge(other, ff_only=True, strict=strict)
            self.assertIsInstance(raised.exception, dml.ConflictError)
            self.assertIsInstance(raised.exception, dml.InvalidStateError)
            self.assertEqual(raised.exception.status, "invalid_state")
            self.assertEqual(stats(self.repo), before)

    def test_stale_and_deleted_destination_conflicts_even_for_noop_and_ff(self):
        root = self.head.commit
        stale = self.repo.refs.heads["main"]
        winner = put(self.head, "x", 1)
        for target, strict in product((root, winner), (False, True)):
            before = stats(self.repo)
            with self.assertRaises(dml.ConflictError) as raised:
                stale.merge(target, strict=strict)
            self.assertNotIsInstance(raised.exception, dml.MergeConflictError)
            self.assertEqual(stats(self.repo), before)
            self.assertEqual(stale.commit, root)
        stale = self.repo.refs.heads["main"]
        descendant_branch = self.fork("descendant", stale)
        descendant = put(descendant_branch, "later", 2)
        divergent_branch = self.fork("divergent", root)
        divergent = put(divergent_branch, "other", 3)
        del self.repo.refs.heads["main"]
        for target, strict in product((stale, root, descendant, divergent), (False, True)):
            before = stats(self.repo)
            with self.assertRaises(dml.ConflictError) as raised:
                stale.merge(target, strict=strict)
            self.assertNotIsInstance(raised.exception, dml.MergeConflictError)
            self.assertEqual(stats(self.repo), before)
        self.assertNotIn("main", self.repo.refs.heads)

    def test_stale_divergent_destination_never_publishes(self):
        other = self.fork()
        put(self.head, "ours", 1)
        put(other, "theirs", 2)
        stale = self.repo.refs.heads["main"]
        winner = put(self.head, "winner", 3)
        before = stats(self.repo)
        for strict, ff_only in product((False, True), repeat=2):
            with self.assertRaises(dml.ConflictError) as raised:
                stale.merge(other, strict=strict, ff_only=ff_only)
            self.assertNotIsInstance(raised.exception, dml.MergeConflictError)
            self.assertEqual(stats(self.repo), before)
            self.assertEqual(self.repo.refs.heads["main"].commit, winner)

    def test_stale_unrelated_and_crisscross_destinations_fail_before_inspection(self):
        a = tree_ids(self.repo, put(self.head, "seed", 1))["seed"]
        b = tree_ids(self.repo, put(self.head, "seed", 2))["seed"]
        root = self.head.commit
        base_a = native_commit(self.repo, {"x": a}, (root,))
        base_b = native_commit(self.repo, {"x": b}, (root,))
        for label, left_parents, right_parents in (
                ("unrelated", (), ()), ("crossed", (base_a, base_b), (base_b, base_a))):
            with self.subTest(topology=label):
                native_commit(self.repo, {"x": a}, left_parents, "main")
                target = native_commit(self.repo, {"x": b}, right_parents)
                stale = self.repo.refs.heads["main"]
                current = self.repo.refs.heads["main"]
                winner = put(current, "winner", 3)
                before = stats(self.repo)
                for strict, ff_only in product((False, True), repeat=2):
                    with self.assertRaises(dml.ConflictError) as raised:
                        stale.merge(target, strict=strict, ff_only=ff_only)
                    self.assertNotIsInstance(raised.exception, dml.MergeConflictError)
                    self.assertEqual(stats(self.repo), before)
                    self.assertEqual(self.repo.refs.heads["main"].commit, winner)
        self.assert_clean()

    def test_strict_unrelated_and_crisscross_histories_fail_closed(self):
        root = self.head.commit
        put(self.head, "x", 1)
        unrelated = native_commit(self.repo, tree_ids(self.repo, self.head.commit))
        before = stats(self.repo)
        with self.assertRaises(dml.MergeConflictError):
            self.head.merge(unrelated, strict=True)
        self.assertEqual(stats(self.repo), before)
        a = self.head.commit
        other = self.fork(source=root)
        b = put(other, "y", 2)
        entries = {**tree_ids(self.repo, a), **tree_ids(self.repo, b)}
        native_commit(self.repo, entries, (a, b), "main")
        native_commit(self.repo, entries, (b, a), "other")
        left, right = self.repo.refs.heads["main"], self.repo.refs.heads["other"]
        before = stats(self.repo)
        with self.assertRaises(dml.MergeConflictError):
            left.merge(right, strict=True)
        self.assertEqual(stats(self.repo), before)
        self.assert_clean()

    def test_genuine_lca_not_shortest_distance_with_shortcut_parents(self):
        root = self.head.commit
        base = put(self.head, "x", 1)
        theirs = self.fork()
        put(self.head, "x", 2)
        intermediate_ours = self.head.commit
        ours = native_commit(self.repo, tree_ids(self.repo, intermediate_ours),
                             (intermediate_ours, root), "main")
        put(theirs, "y", 3)
        intermediate_theirs = theirs.commit
        their_tip = native_commit(self.repo, tree_ids(self.repo, intermediate_theirs),
                                  (intermediate_theirs, root), "other")
        # Root is one edge from both tips, while the unique genuine LCA base
        # is two edges from each. A shortest-distance heuristic selects root.
        self.head = self.repo.refs.heads["main"]
        merged = self.head.merge(their_tip)
        self.assertEqual(merged["x"].value, 2)
        self.assertEqual(merged["y"].value, 3)
        self.assertEqual(merged.parents, (ours, their_tip))
        self.assert_clean()

    def test_deep_history_is_iterative_and_shared_ancestors_are_not_cycles(self):
        root = self.head.commit
        with self.repo._transaction(write=True) as tx:
            _, tree, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, root.id))
            current = root.id
            for _ in range(1400):
                current = core.txn_put_object(tx, core.REC_COMMIT,
                    core.object_encode(core.REC_COMMIT, tree, current))
        tip = dml.Commit(self.repo, current)
        self.assertEqual(self.head.merge(tip).id, current)
        self.assertEqual(self.head.merge(root).id, current)
        self.assert_clean()

    def test_missing_or_garbage_collected_other_commit_is_integrity_failure(self):
        before = stats(self.repo)
        with self.assertRaises(dml.IntegrityError) as raised:
            self.head.merge(dml.Commit(self.repo, b"z" * 16))
        self.assertEqual(raised.exception.status, "not_found")
        self.assertEqual(stats(self.repo), before)
        other = self.fork()
        detached = put(other, "detached", 1)
        del self.repo.refs.heads["other"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        before = stats(self.repo)
        with self.assertRaises(dml.IntegrityError):
            self.head.merge(detached)
        self.assertEqual(stats(self.repo), before)

    def test_stale_guard_precedes_missing_source_in_native_analysis(self):
        stale = self.repo.refs.heads["main"]
        put(self.head, "winner", 1)
        missing = dml.Commit(self.repo, b"z" * 16)
        before = stats(self.repo)
        for strict, ff_only in product((False, True), repeat=2):
            with self.assertRaises(dml.ConflictError) as raised:
                stale.merge(missing, strict=strict, ff_only=ff_only)
            self.assertNotIsInstance(raised.exception, dml.MergeConflictError)
        self.assertEqual(stats(self.repo), before)

    def test_service_error_adapter_preserves_category_cause_and_cleanup(self):
        # Only error conversion is mocked. Native graph/fault checks live in C.
        cases = [("integrity_error", "not_found", "merge.graph", dml.IntegrityError, "not_found"),
                 ("resource_error", "map_full", "merge.graph", dml.MapFullError, "map_full"),
                 ("core_error", "storage_error", "merge.apply", dml.StorageError, "storage_error"),
                 ("invalid_bounds", "ok", "merge.graph", dml.InvalidArgumentError, "invalid_bounds"),
                 ("conflict", "invalid_state", "merge.guard", dml.ConflictError, "invalid_state"),
                 ("unsupported_profile", "ok", "merge.policy", dml.MergeConflictError, "invalid_state")]
        before = stats(self.repo)
        for code, cause, stage, cls, status in cases:
            error = core.Error(code, 41, "service conversion fixture")
            error.cause, error.stage = cause, stage
            error.cleanup_native_code, error.cleanup_detail = 42, "cleanup fixture"
            with self.subTest(code=code), patch.object(core, "merge_plan", side_effect=error):
                with self.assertRaises(cls) as raised:
                    self.head.merge(self.head)
            failure = raised.exception
            self.assertEqual((failure.status, failure.native_code, failure.detail),
                             (status, 41, "service conversion fixture"))
            self.assertEqual((failure.cause, failure.stage, failure.cleanup_native_code, failure.cleanup_detail),
                             (cause, stage, 42, "cleanup fixture"))
        self.assertEqual(stats(self.repo), before)

    def test_transaction_commit_failure_never_advances_python_head(self):
        other = self.fork()
        ours = put(self.head, "ours", 1)
        put(other, "theirs", 2)
        before = stats(self.repo)
        # The actual Tree/Commit/ref writes happen; failure before native commit
        # causes the real transaction to abort, not a fake object-store rollback.
        with patch.object(core, "txn_commit", side_effect=core.Error("storage_error", 42, "commit fault")):
            with self.assertRaises(dml.StorageError):
                self.head.merge(other)
        self.assertEqual(self.head.commit, ours)
        self.assertEqual(self.repo.refs.heads["main"].commit, ours)
        self.assertEqual(stats(self.repo), before)

    def test_fast_forward_update_and_commit_faults_roll_back_ref_and_python_head(self):
        other = self.fork()
        tip = put(other, "theirs", 2)
        ours = self.head.commit
        before = stats(self.repo)
        apply = core.merge_apply
        def fail_after_update(tx, plan):
            apply(tx, plan)
            raise core.Error("storage_error", 43, "FF post-apply fault")
        for operation, failure in (("merge_apply", fail_after_update),
                                   ("txn_commit", core.Error("storage_error", 44, "FF commit fault"))):
            kwargs = {"side_effect": failure} if isinstance(failure, Exception) else {"new": failure}
            with self.subTest(operation=operation), patch.object(core, operation, **kwargs):
                with self.assertRaises(dml.StorageError):
                    self.head.merge(other)
            self.assertEqual(self.head.commit, ours)
            self.assertEqual(self.repo.refs.heads["main"].commit, ours)
            self.assertEqual(stats(self.repo), before)
        self.assertEqual(self.head.merge(other), tip)

    def test_native_update_failure_rolls_back_real_new_tree_commit_and_ref(self):
        other = self.fork()
        ours = put(self.head, "ours", 1)
        put(other, "theirs", 2)
        before = stats(self.repo)
        apply = core.merge_apply
        def fail_after_real_update(tx, plan):
            apply(tx, plan)
            raise core.Error("storage_error", 73, "test-only post-apply fault")
        with patch.object(core, "merge_apply", fail_after_real_update):
            with self.assertRaises(dml.StorageError) as raised:
                self.head.merge(other)
        self.assertEqual((raised.exception.native_code, raised.exception.detail),
                         (73, "test-only post-apply fault"))
        self.assertEqual(self.head.commit, ours)
        self.assertEqual(self.repo.refs.heads["main"].commit, ours)
        self.assertEqual(stats(self.repo), before)
        self.assertEqual(len(self.head.merge(other).parents), 2)  # No retry state leaked.
        self.assert_clean()

    def test_default_conflict_unrelated_and_crisscross_publication_faults_are_atomic(self):
        a = tree_ids(self.repo, put(self.head, "seed", 1))["seed"]
        b = tree_ids(self.repo, put(self.head, "seed", 2))["seed"]
        root = self.head.commit
        base_a = native_commit(self.repo, {"x": a}, (root,))
        base_b = native_commit(self.repo, {"x": b}, (root,))
        apply = core.merge_apply
        def fail_after_update(tx, plan):
            apply(tx, plan)
            raise core.Error("storage_error", 74, "default merge post-apply fault")
        for label, left_parents, right_parents in (
                ("conflict", (root,), (root,)), ("unrelated", (), ()),
                ("crossed", (base_a, base_b), (base_b, base_a))):
            with self.subTest(topology=label):
                ours = native_commit(self.repo, {"x": a}, left_parents, "main")
                theirs = native_commit(self.repo, {"x": b}, right_parents)
                head = self.repo.refs.heads["main"]
                before = stats(self.repo)
                with patch.object(core, "merge_apply", fail_after_update), \
                     self.assertRaises(dml.StorageError):
                    head.merge(theirs)
                self.assertEqual(head.commit, ours)
                self.assertEqual(self.repo.refs.heads["main"].commit, ours)
                self.assertEqual(stats(self.repo), before)
                merged = head.merge(theirs)
                self.assertEqual(merged.parents, (ours, theirs))
                self.assertEqual(tree_ids(self.repo, merged), {"x": a})
        self.assert_clean()

    def test_input_guards_foreign_repository_and_closed_lifetime(self):
        before = stats(self.repo)
        for target in (None, self.head.id, 1, object()):
            with self.assertRaises(dml.InvalidArgumentError):
                self.head.merge(target)
        for option in ("ff_only", "strict"):
            for value in (None, 0, 1, "yes", object()):
                with self.assertRaises(dml.InvalidArgumentError):
                    self.head.merge(self.head, **{option: value})
        with dml.open(Path(self.directory.name) / "foreign", create=True) as repo:
            for target in (repo.refs.heads["main"], repo.refs.heads["main"].commit):
                with self.assertRaises(dml.InvalidArgumentError):
                    self.head.merge(target)
        self.assertEqual(stats(self.repo), before)
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            self.head.merge(self.head)


class NativePlanTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name) / "repo"
        self.repo = dml.open(self.path, create=True)

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def test_all_four_commit_dags_and_tip_pairs_match_independent_path_oracle(self):
        head = self.repo.refs.heads["main"]
        dag = tree_ids(self.repo, put(head, "seed", 1))["seed"]
        self.repo.refs.heads["destination"] = head
        vertices = tuple(range(4))
        possible = [(child, parent) for child in vertices for parent in vertices if parent < child]
        for mask in range(1 << len(possible)):
            graph = {node: tuple(parent for index, (child, parent) in enumerate(possible)
                                 if child == node and mask & (1 << index)) for node in vertices}
            commits = {}
            for node in vertices:
                commits[node] = native_commit(self.repo, {f"v{node}": dag},
                                              tuple(commits[parent] for parent in graph[node]))
            def reaches(start, target):
                # Independent exhaustive finite-path oracle, not native indexing.
                paths = [(start,)]
                while paths:
                    path = paths.pop()
                    if path[-1] == target:
                        return True
                    paths.extend(path + (parent,) for parent in graph[path[-1]])
                return False
            for ours, theirs in product(vertices, repeat=2):
                with self.repo._transaction(write=True) as tx:
                    core.txn_ref_update(tx, b"destination", commits[ours].id)
                with self.repo._transaction() as tx:
                    plan = core.merge_plan(tx, core.REF_HEAD, b"destination", commits[ours].id,
                                           commits[theirs].id, False, False)
                    try:
                        result = core.merge_plan_info(plan)
                    finally:
                        core.merge_plan_close(plan)
                if reaches(ours, theirs):
                    expected_outcome, expected_bases = "noop", ()
                elif reaches(theirs, ours):
                    expected_outcome, expected_bases = "fast_forward", ()
                else:
                    expected_outcome = "merged"
                    shared = {v for v in vertices if reaches(ours, v) and reaches(theirs, v)}
                    expected_bases = tuple(sorted(commits[v].id for v in shared
                        if not any(v != w and reaches(w, v) for w in shared)))
                self.assertEqual((result["outcome"], result["bases"]),
                                 (expected_outcome, expected_bases), (graph, ours, theirs))

    def test_native_strict_and_default_identity_truth_tables(self):
        head = self.repo.refs.heads["main"]
        ids = [None]
        for value in range(3):
            ids.append(tree_ids(self.repo, put(head, "seed", value))["seed"])
        root = head.commit
        self.repo.refs.heads["destination"] = head
        for base, ours, theirs in product(ids, repeat=3):
            entries = [{"x": value} if value is not None else {} for value in (base, ours, theirs)]
            ancestor = native_commit(self.repo, entries[0], (root,))
            left = native_commit(self.repo, entries[1], (ancestor, root))
            right = native_commit(self.repo, entries[2], (ancestor,))
            expected = theirs if ours == base else ours
            expected_tree = {} if expected is None else {"x": expected}
            for strict in (False, True):
                with self.repo._transaction(write=True) as tx:
                    core.txn_ref_update(tx, b"destination", left.id)
                destination = self.repo.refs.heads["destination"]
                with self.subTest(base=base, ours=ours, theirs=theirs, strict=strict):
                    if strict and ours != theirs and ours != base and theirs != base:
                        before = stats(self.repo)
                        with self.assertRaises(dml.MergeConflictError):
                            destination.merge(right, strict=True)
                        self.assertEqual(stats(self.repo), before)
                    else:
                        result = destination.merge(right, strict=strict)
                        self.assertEqual(tree_ids(self.repo, result), expected_tree)
                        self.assertEqual(result.parents, (left, right))

    def test_more_than_256_genuine_bases_reject_before_publication(self):
        head = self.repo.refs.heads["main"]
        dag = tree_ids(self.repo, put(head, "seed", 1))["seed"]
        roots = tuple(native_commit(self.repo, {f"v{index}": dag}) for index in range(257))
        ours = native_commit(self.repo, {}, roots, "main")
        theirs = native_commit(self.repo, {}, tuple(reversed(roots)))
        destination = self.repo.refs.heads["main"]
        before = stats(self.repo)
        for strict in (False, True):
            with self.assertRaises(dml.InvalidArgumentError) as raised:
                destination.merge(theirs, strict=strict)
            self.assertEqual(raised.exception.status, "invalid_bounds")
            self.assertEqual(destination.commit, ours)
            self.assertEqual(stats(self.repo), before)

    def test_plan_and_copied_result_survive_transaction_and_repository(self):
        head = self.repo.refs.heads["main"]
        old = head.id
        target = put(head, "x", 1)
        self.repo.refs.heads["destination"] = dml.Commit(self.repo, old)
        with self.repo._transaction() as tx:
            plan = core.merge_plan(tx, core.REF_HEAD, b"destination", old, target.id, True, False)
            copied = core.merge_plan_info(plan)
        self.repo.close()
        self.assertEqual(core.merge_plan_info(plan), copied)
        self.repo = dml.open(self.path)
        with self.repo._transaction(write=True) as tx:
            self.assertEqual(core.merge_apply(tx, plan), copied)
        core.merge_plan_close(plan)
        core.merge_plan_close(plan)
        self.assertEqual(self.repo.refs.heads["destination"].id, target.id)
        self.assertEqual(copied["parents"], (old,))
        with self.assertRaises(core.Error):
            core.merge_plan_info(plan)

    def test_stale_head_and_index_plan_apply_reject_original_guards(self):
        head = self.repo.refs.heads["main"]
        root = head.id
        target = put(head, "x", 1).id
        for kind in (core.REF_HEAD, core.REF_INDEX):
            with self.repo._transaction(write=True) as tx:
                core.txn_ref_update_expected(tx, kind, b"guarded", root, None)
            with self.repo._transaction() as tx:
                plan = core.merge_plan(tx, kind, b"guarded", root, target, False, False)
            with self.repo._transaction(write=True) as tx:
                core.txn_ref_update_expected(tx, kind, b"guarded", target, root)
            before = stats(self.repo)
            # Use the raw API to preserve the native service code under test.
            tx = core.txn_begin(self.repo._handle, core.TXN_WRITE)
            try:
                with self.assertRaises(core.Error) as raised:
                    core.merge_apply(tx, plan)
                self.assertEqual(raised.exception.args[0], "conflict")
            finally:
                core.txn_abort(tx)
                core.merge_plan_close(plan)
            self.assertEqual(stats(self.repo), before)

    def test_plan_binding_shape_thread_and_closed_lifetime_checks(self):
        from concurrent.futures import ThreadPoolExecutor
        head = self.repo.refs.heads["main"]
        root = head.id
        with self.repo._transaction() as tx:
            for flags in ((0, False), (False, 1), (None, False)):
                with self.assertRaises(TypeError):
                    core.merge_plan(tx, core.REF_HEAD, b"main", root, root, *flags)
            for kind, name, expected in ((core.REF_TAG, b"main", root),
                                         (core.REF_HEAD, b"bad/name", root),
                                         (core.REF_HEAD, b"main", None)):
                with self.assertRaises(core.Error):
                    core.merge_plan(tx, kind, name, expected, root, False, False)
            plan = core.merge_plan(tx, core.REF_HEAD, b"main", root, root, False, False)
        with ThreadPoolExecutor(max_workers=1) as pool:
            for operation in (core.merge_plan_info, core.merge_plan_close):
                with self.assertRaisesRegex(RuntimeError, "creating thread"):
                    pool.submit(operation, plan).result()
        self.assertEqual(core.merge_plan_info(plan)["outcome"], "noop")
        core.merge_plan_close(plan)
        with self.assertRaises(TypeError):
            core.merge_plan_info(object())


def allocation_faults():
    """CPython allocator sweep: caught MemoryError must leave a committable no-op."""
    import _testcapi
    with tempfile.TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE))
        root = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree))
        child = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, root))
        core.txn_ref_create(tx, b"main", root)
        core.txn_commit(tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        plan = core.merge_plan(tx, core.REF_HEAD, b"main", root, child, False, False)
        core.txn_abort(tx)
        failures = 0
        try:
            for position in range(96):
                tx = core.txn_begin(repo, core.TXN_WRITE)
                operands = (tx, plan)
                failed = False
                _testcapi.set_nomemory(position, position + 1)
                try:
                    result = core.merge_apply(*operands)
                except MemoryError:
                    failed = True
                finally:
                    _testcapi.remove_mem_hooks()
                if failed:
                    failures += 1
                    assert core.txn_ref_read_raw(tx, core.REF_HEAD, None, b"main") == root
                    # A direct caller may catch MemoryError and commit: no merge
                    # publication may have happened before result allocation.
                    core.txn_commit(tx)
                else:
                    assert result["new"] == child
                    assert core.txn_ref_read_raw(tx, core.REF_HEAD, None, b"main") == child
                    core.txn_abort(tx)
            assert failures > 0
            print(f"Merge binding allocation cleanup: {failures} injected failures; caught/committed writers unchanged")
        finally:
            core.merge_plan_close(plan)
            core.repo_close(repo)


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-faults"]:
        allocation_faults()
    else:
        unittest.main()
