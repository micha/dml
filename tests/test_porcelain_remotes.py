"""M5 typed definition CRUD, external options and offline lazy ref identity."""

from dataclasses import FrozenInstanceError
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core, remotes, builtin, calls, cli


class PorcelainRemoteTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.directory = Path(self.temp.name).resolve(strict=True)
        self.path = self.directory / "repo"
        self.repo = dml.open(self.path, create=True)
        self.root = self.repo.refs.heads["main"].commit

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def origin(self):
        self.repo.remotes["origin"] = dml.SshRemote(host="dml-peer")
        return self.repo.remotes["origin"]

    def advance(self, kind, name="same", remote="origin"):
        fn = core.txn_tracking_ref_advance_expected if kind == "head" else core.txn_tracking_tag_advance_expected
        with self.repo._transaction(write=True) as tx:
            fn(tx, remote.encode(), name.encode(), self.root.id, None)

    def test_repack_native_porcelain_options_guards_and_empty_noop(self):
        from contextlib import contextmanager
        from types import SimpleNamespace
        from daggerml._object_store import ObjectStoreEndpoint
        self.repo.remotes["packed"] = dml.PluginRemote("custom", {"label": "repack"})
        origin = self.repo.remotes["packed"]
        observed, reads, features = [], [], ["get_range"]
        @contextmanager
        def endpoint(target, options):
            observed.append(options)
            store = SimpleNamespace(identity="01" * 32, get_metadata=lambda: reads.append(1) or (None, None))
            receiver = ObjectStoreEndpoint(store, target, options.map_size, pack_cache=options.pack_cache)
            receiver._driver_capabilities = lambda: {"features": features}
            yield receiver
        before = (self.path / "data.mdb").read_bytes()
        with patch("daggerml._incremental_sync.endpoint", endpoint):
            result = origin.repack(timeout=12, runtime_options={"head_workers": 2})
            copied = dict(result)
            self.assertEqual(result, dict(kept_packs=0, replaced_packs=0, new_packs=0,
                attempted=False, published=False, unknown=False, terminal=True, closed=True))
            self.assertEqual(observed[-1].pack_cache, str(self.path / ".dml-pack-cache"))
            self.assertEqual(observed[-1].timeout, 12)
            self.assertEqual(observed[-1].runtime_options, {"head_workers": 2})
            origin.repack(pack_cache=self.directory / "override")
            self.assertEqual(observed[-1].pack_cache, str(self.directory / "override"))
            self.assertEqual(copied, result)
            for options in ({"timeout": True}, {"timeout": -1}, {"pack_cache": "bad\0path"}, {"runtime_options": []}):
                with self.assertRaises(dml.InvalidArgumentError): origin.repack(**options)
            with self.assertRaises(dml.InvalidArgumentError): origin.with_options(piece_budget=0).repack()
            self.assertFalse((self.path / ".dml-pack-cache").exists())
            self.assertEqual((self.path / "data.mdb").read_bytes(), before)
            features.clear(); count = len(reads)
            with self.assertRaises(dml.UnsupportedProfileError): origin.repack()
            self.assertEqual(len(reads), count)
            origin.retarget(dml.PluginRemote("custom", {"label": "replacement"}))
            with self.assertRaises(dml.ConflictError): origin.repack()
        with self.assertRaises(dml.UnsupportedProfileError): self.origin().repack()
        parser = cli._parser()
        args = parser.parse_args(["--pack-cache", "cache", "--timeout", "5", "--runtime-option", "head_workers=2",
                                  "--json", "repack", "--remote", "packed"])
        cli._validate(args)
        self.assertEqual(args.runtime_options, {"head_workers": 2})
        with self.assertRaises(cli.UsageError):
            cli._validate(parser.parse_args(["--piece-budget", "0", "repack", "--remote", "packed"]))

    def test_descriptor_kinds_canonical_validation_and_copies(self):
        targets = [dml.FilesystemRemote(str(self.directory / "not-opened")),
                   dml.SshRemote(host="dml-peer"),
                   dml.S3Remote(bucket="sample-bucket", prefix="dml/repo", region="us-east-1"),
                   dml.PluginRemote("custom", {"nested": [{"scope": "unit"}]})]
        for descriptor, backend in zip(targets, ("filesystem", "ssh", "s3", "custom")):
            self.assertEqual(descriptor.backend, backend)
            data = remotes.canonical_target(backend.encode(), descriptor.target)
            self.repo.remotes[backend] = descriptor
            self.assertEqual(self.repo.remotes[backend].target, descriptor)
            with self.repo._transaction() as tx:
                self.assertEqual(core.txn_remote_get(tx, backend.encode()), (backend.encode(), data))
            with self.assertRaises((FrozenInstanceError, AttributeError)):
                descriptor.backend = "changed"
            copied = descriptor.target
            copied["changed"] = True
            self.assertNotIn("changed", descriptor.target)
        self.assertFalse((self.directory / "not-opened").exists())
        value = {"nested": [{"scope": "unit"}]}
        descriptor = dml.PluginRemote("custom", value)
        value["nested"][0]["scope"] = "changed"
        self.assertEqual(descriptor.target, {"nested": [{"scope": "unit"}]})
        self.assertEqual(dml.PluginRemote("custom", b'{"b":2,"a":1}'),
                         dml.PluginRemote("custom", {"a": 1, "b": 2}))

    def test_descriptor_invalid_inputs_and_secrets_are_not_reported(self):
        marker = "SECRET-do-not-report"
        invalid = [lambda: dml.FilesystemRemote("relative"), lambda: dml.FilesystemRemote(self.directory),
                   lambda: dml.SshRemote(host="user@host"), lambda: dml.SshRemote(host="-option"),
                   lambda: dml.S3Remote(bucket="127.0.0.1", prefix="x", region="us-east-1"),
                   lambda: dml.S3Remote(bucket="valid-bucket", prefix="../x", region="us-east-1"),
                   lambda: dml.S3Remote(bucket="valid-bucket", prefix="x" * 878, region="us-east-1"),
                   lambda: dml.PluginRemote("ssh", {}), lambda: dml.PluginRemote("bad/name", {}),
                   lambda: dml.PluginRemote(b"custom", {}), lambda: dml.PluginRemote("custom", []),
                   lambda: dml.PluginRemote("custom", '{"a":1,"a":2}'),
                   lambda: dml.PluginRemote("custom", '{"x":{"a":1,"a":2}}'),
                   lambda: dml.PluginRemote("custom", {"x": float("nan")}),
                   lambda: dml.PluginRemote("custom", {"x": "\ud800"}),
                   lambda: dml.PluginRemote("custom", {"x": "\0"}),
                   lambda: dml.PluginRemote("custom", {"x": object()}),
                   lambda: dml.PluginRemote("custom", {"x": "x" * 4096})]
        for key in ("credentials", "TIMEOUT", "piece_budget", "ssh_config", "pack_cache", "runtime_options"):
            invalid.append(lambda key=key: dml.PluginRemote("custom", {"nested": [{key: marker}]}))
        for action in invalid:
            with self.subTest(action=action), self.assertRaises(dml.InvalidArgumentError) as caught:
                action()
            self.assertNotIn(marker, str(caught.exception))
        self.assertEqual(list(self.repo.remotes), [])

    def test_mapping_create_only_iteration_defaults_and_legacy_modules(self):
        origin = self.origin()
        self.repo.remotes["aaa"] = dml.PluginRemote("custom", {})
        self.assertEqual(list(self.repo.remotes), ["aaa", "origin"])
        self.assertEqual(len(self.repo.remotes), 2)
        self.assertIn("origin", self.repo.remotes)
        self.assertNotIn("missing", self.repo.remotes)
        self.assertIsNone(self.repo.remotes.get("missing"))
        self.assertEqual(self.repo.remotes.get("missing", 5), 5)
        self.assertEqual(self.repo.remotes.pop("missing", 6), 6)
        with self.assertRaises(dml.NotFoundError):
            self.repo.remotes["missing"]
        with self.assertRaises(dml.InvalidStateError):
            self.repo.remotes["origin"] = origin.target
        for value in (origin, {}, "ssh", self.root, None):
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.remotes["new"] = value
        self.assertEqual(remotes.get_remote(self.repo._handle, b"origin"), (b"ssh", {"host": "dml-peer"}))
        self.assertTrue(all(module is not None for module in (core, builtin, calls, remotes, cli)))
        removed = self.repo.remotes.pop("origin")
        self.assertEqual((removed.name, removed.target), (origin.name, origin.target))
        del self.repo.remotes["aaa"]
        self.assertEqual(list(self.repo.remotes), [])
        with self.assertRaises(TypeError):
            self.repo.remotes.pop("absent", 1, 2)

    def test_malformed_stored_target_fails_closed_without_partial_mapping(self):
        self.origin()
        malformed = b'{"host": "noncanonical"}'
        with self.repo._transaction(write=True) as tx:
            core.txn_remote_create(tx, b"bad", b"ssh", malformed)
        for action in (lambda: self.repo.remotes["bad"], lambda: list(self.repo.remotes),
                       lambda: len(self.repo.remotes), lambda: self.repo.remotes.pop("bad", None)):
            with self.assertRaises(dml.IntegrityError):
                action()
        with self.repo._transaction() as tx:
            self.assertEqual(core.txn_remote_get(tx, b"bad"), (b"ssh", malformed))
            self.assertEqual(core.txn_remote_get(tx, b"origin"), (b"ssh", b'{"host":"dml-peer"}'))

    def test_orphan_tracking_blocks_public_definition_create(self):
        self.advance("tag")
        with self.assertRaises(dml.InvalidStateError):
            self.repo.remotes["origin"] = dml.SshRemote(host="peer")
        self.assertEqual(list(self.repo.remotes), [])
        self.assertEqual(self.repo.refs.remotes["origin"].tags["same"].id, self.root.id)
        del self.repo.refs.remotes["origin"].tags["same"]
        self.repo.remotes["origin"] = dml.SshRemote(host="peer")
        self.assertEqual(self.repo.remotes["origin"].target.target, {"host": "peer"})

    def test_mapping_pop_is_same_writer_and_does_not_silently_prune(self):
        self.origin()
        events = []
        get, delete = core.txn_remote_get, core.txn_remote_delete_expected
        def observe_get(tx, name):
            events.append(("get", tx))
            return get(tx, name)
        def observe_delete(tx, name, backend, data):
            events.append(("delete", tx))
            return delete(tx, name, backend, data)
        with patch.object(core, "txn_remote_get", observe_get), patch.object(core, "txn_remote_delete_expected", observe_delete):
            self.repo.remotes.pop("origin")
        self.assertEqual([event[0] for event in events], ["get", "delete"])
        self.assertIs(events[0][1], events[1][1])
        self.origin()
        self.advance("tag")
        for action in (lambda: self.repo.remotes.pop("origin"), lambda: self.repo.remotes.__delitem__("origin")):
            with self.assertRaises(dml.InvalidStateError):
                action()
        self.assertIn("origin", self.repo.remotes)
        self.assertEqual(self.repo.refs.remotes["origin"].tags["same"].id, self.root.id)

    def test_lazy_selectors_are_typed_not_tracking_and_lookup_remains_offline(self):
        with patch("daggerml._incremental_sync.endpoint", side_effect=AssertionError("endpoint IO")), \
             patch("subprocess.Popen", side_effect=AssertionError("process IO")), \
             patch("shutil.which", side_effect=AssertionError("adapter discovery")), \
             patch("pathlib.Path.resolve", side_effect=AssertionError("path IO")):
            origin = self.origin()
            head, tag = origin.refs.heads["same"], origin.refs.tags["same"]
            absent = origin.refs.tags["not-observed"]
            self.assertEqual((head.remote, head.kind, head.name), (origin, "head", "same"))
            self.assertEqual((tag.remote, tag.kind, tag.name), (origin, "tag", "same"))
            self.assertNotEqual(head, tag)
            self.assertEqual(absent.kind, "tag")
            self.assertEqual(list(self.repo.refs.remotes), [])
        for value in (head, tag, self.repo.remotes):
            for attr in ("push", "pull", "prepare"):
                self.assertFalse(hasattr(value, attr))
        for attr in ("fetch", "push", "pull", "prepare"):
            self.assertTrue(callable(getattr(origin, attr)))
        for selector in (head, tag):
            self.assertNotIsInstance(selector, dml.Commit)
            for attr in ("id", "value", "dag", "delete", "tag_name"):
                self.assertFalse(hasattr(selector, attr))
            with self.assertRaises((FrozenInstanceError, AttributeError)):
                selector.name = "changed"
        with self.assertRaises(TypeError):
            list(origin.refs.heads)
        with self.assertRaises(dml.InvalidStateError):
            del origin.refs.heads["same"]
        self.advance("head")
        self.advance("tag")
        self.assertIsNone(self.repo.refs.remotes["origin"].tags["same"].tag_name)
        self.assertEqual(tag.name, "same")

    def test_pinned_handle_retarget_delete_and_value_aba(self):
        origin = self.origin()
        replacement = dml.SshRemote(host="new-peer")
        moved = origin.retarget(replacement)
        self.assertEqual(moved.target, replacement)
        self.assertEqual(origin.target, dml.SshRemote(host="dml-peer"))
        for action in (origin.delete, lambda: origin.retarget(origin.target)):
            with self.assertRaises(dml.ConflictError):
                action()
        self.assertEqual(origin.refs.tags["v0"].remote.target, origin.target)
        with self.repo._transaction() as tx:
            with self.assertRaises(dml.ConflictError):
                origin._check_current(tx)
            moved._check_current(tx)
        moved.delete()
        with self.assertRaises(dml.ConflictError):
            moved.delete()
        # Value guards intentionally cannot detect deletion/recreation at identical bytes.
        self.repo.remotes["origin"] = origin.target
        origin.delete()
        self.assertNotIn("origin", self.repo.remotes)

    def test_both_kind_pruning_and_late_failure_preserve_every_row(self):
        origin = self.origin()
        self.repo.remotes["origin2"] = dml.SshRemote(host="adjacent")
        self.advance("head")
        self.advance("tag")
        self.advance("tag", remote="origin2")
        expected = [("same", self.root)]
        for options in ({}, {"expected_tracking": expected}, {"expected_tracking_tags": expected},
                        {"expected_tracking": expected, "expected_tracking_tags": [("same", dml.Commit(self.repo, b"z" * 16))]}):
            with self.assertRaises(dml.InvalidStateError):
                origin.retarget(dml.SshRemote(host="new"), **options)
            self.assertEqual(self.repo.remotes["origin"].target, origin.target)
            self.assertEqual(self.repo.refs.remotes["origin"].heads["same"].id, self.root.id)
            self.assertEqual(self.repo.refs.remotes["origin"].tags["same"].id, self.root.id)
        apply = core.txn_remote_apply_expected
        def fail_after_apply(*args):
            apply(*args)
            raise core.Error("map_full", 0, "test-only late failure")
        with patch.object(core, "txn_remote_apply_expected", fail_after_apply):
            with self.assertRaises(dml.MapFullError):
                origin.retarget(dml.SshRemote(host="new"), expected_tracking=expected, expected_tracking_tags=expected)
        self.assertEqual(self.repo.remotes["origin"].target, origin.target)
        self.assertEqual(self.repo.refs.remotes["origin"].heads["same"].id, self.root.id)
        self.assertEqual(self.repo.refs.remotes["origin"].tags["same"].id, self.root.id)
        moved = origin.retarget(dml.SshRemote(host="new"), expected_tracking=expected, expected_tracking_tags=expected)
        self.assertEqual(list(self.repo.refs.remotes), ["origin2"])
        self.assertEqual(self.repo.refs.remotes["origin2"].tags["same"].id, self.root.id)
        moved.delete()
        self.assertEqual(list(self.repo.remotes), ["origin2"])

    def test_native_plan_owns_stored_shape_precedence_before_stale_definition(self):
        origin = self.origin()
        origin.retarget(dml.SshRemote(host="changed"))
        # Native damage wins even for an old pinned definition. A Python
        # definition precheck must not bypass the combined native guard service.
        with patch.object(core, "txn_remote_apply_expected",
                side_effect=core.Error("integrity_error", 51, "damaged tracking guard")) as apply:
            with self.assertRaises(dml.IntegrityError) as caught:
                origin.delete()
        apply.assert_called_once()
        self.assertEqual((caught.exception.status, caught.exception.native_code), ("integrity_error", 51))

    def test_pruning_host_iteration_and_combined_plan_are_bounded(self):
        origin = self.origin()
        consumed = []
        def pairs():
            for number in range(258):
                consumed.append(number)
                yield "n%03d" % number, self.root
        with patch.object(self.repo, "_transaction", side_effect=AssertionError("opened writer")):
            with self.assertRaises(dml.InvalidArgumentError) as caught:
                origin.delete(expected_tracking=pairs())
            self.assertEqual(caught.exception.status, "invalid_bounds")
            self.assertEqual(len(consumed), 257)
            with self.assertRaises(dml.InvalidArgumentError) as caught:
                origin.delete(expected_tracking=[("n%03d" % number, self.root) for number in range(256)],
                              expected_tracking_tags=[("tag", self.root)])
            self.assertEqual(caught.exception.status, "invalid_bounds")

    def test_pruning_inputs_require_unique_typed_same_repository_snapshots(self):
        origin = self.origin()
        for values in (None, [("same", self.root.id)], [("same", None)], [(b"same", self.root)],
                       [("bad/name", self.root)], [("same", self.root), ("same", self.root)], ["x"]):
            with self.assertRaises(dml.InvalidArgumentError):
                origin.delete(expected_tracking=values)
        with dml.open(self.directory / "other", create=True) as other:
            with self.assertRaises(dml.InvalidArgumentError):
                origin.delete(expected_tracking_tags=[("same", other.refs.heads["main"])])
        with self.assertRaises(dml.InvalidArgumentError):
            origin.retarget({"host": "new"})
        self.assertIn("origin", self.repo.remotes)

    def test_options_replace_clear_freeze_and_never_persist_or_repr(self):
        origin = self.origin()
        marker = "SECRET-do-not-report"
        supplied = {"credentials": {"token": [marker]}}
        configured = origin.with_options(timeout=4, ssh_config=self.directory / "config",
                                         pack_cache="cache", piece_budget=0, runtime_options=supplied)
        supplied["credentials"]["token"][0] = "changed"
        self.assertEqual(configured.options["runtime_options"]["credentials"]["token"], [marker])
        returned = configured.options
        returned["runtime_options"].clear()
        self.assertIn("credentials", configured.options["runtime_options"])
        self.assertEqual(origin.options, {})
        changed = configured.with_options(timeout=None, runtime_options={"head_workers": 2})
        self.assertNotIn("timeout", changed.options)
        self.assertEqual(changed.options["runtime_options"], {"head_workers": 2})
        self.assertIn("credentials", configured.options["runtime_options"])
        for value in (origin, configured, configured.refs.tags["v0"], configured.target):
            self.assertNotIn(marker, repr(value))
        with self.repo._transaction() as tx:
            self.assertEqual(core.txn_remote_get(tx, b"origin"), (b"ssh", b'{"host":"dml-peer"}'))
        self.assertEqual(self.repo.remotes["origin"].options, {})
        moved = configured.retarget(dml.SshRemote(host="replacement"))
        self.assertEqual(moved.options, {})
        self.assertIn("credentials", configured.options["runtime_options"])
        self.assertEqual(sorted(p.name for p in self.path.iterdir()), ["data.mdb", "lock.mdb"])
        self.repo.close()
        with dml.open(self.path) as reopened:
            self.assertEqual(reopened.remotes["origin"].options, {})

    def test_options_invalid_values_do_not_leak_secrets(self):
        origin = self.origin()
        marker = "SECRET-do-not-report"
        cyclic = {}; cyclic["cycle"] = cyclic
        bad = [{"unknown": marker}, {"timeout": True}, {"timeout": "1"}, {"timeout": 0},
               {"timeout": 86401}, {"timeout": float("inf")}, {"piece_budget": True},
               {"piece_budget": -1}, {"piece_budget": 1.5}, {"ssh_config": b"bytes"},
               {"ssh_config": ""}, {"pack_cache": "\0"}, {"manifest_cache": "old-alias"}, {"runtime_options": []},
               {"runtime_options": {1: marker}}, {"runtime_options": {"x": float("nan")}},
               {"runtime_options": {"x": object()}}, {"runtime_options": {"x": "\ud800"}},
               {"runtime_options": cyclic}, {"runtime_options": {"x": "x" * 4096}}]
        for values in bad:
            with self.assertRaises(dml.InvalidArgumentError) as caught:
                origin.with_options(**values)
            self.assertNotIn(marker, str(caught.exception))
        self.assertEqual(origin.options, {})

    def test_names_lifetime_and_no_hidden_refresh(self):
        origin = self.origin()
        selector = origin.refs.tags["v0"]
        for bad in ("", "bad/name", "é", "-bad", "x" * 129, b"origin", 1):
            for action in (lambda: self.repo.remotes[bad], lambda: origin.refs.tags[bad],
                           lambda: self.repo.remotes.pop(bad, None)):
                with self.assertRaises(dml.InvalidArgumentError):
                    action()
        self.repo.close()
        self.assertEqual((origin.name, selector.name, origin.target.target), ("origin", "v0", {"host": "dml-peer"}))
        for action in (lambda: self.repo.remotes["origin"], lambda: list(self.repo.remotes),
                       lambda: origin.refs.tags["v0"], lambda: origin.with_options(timeout=1),
                       origin.delete, lambda: origin.retarget(origin.target)):
            with self.assertRaises(dml.InvalidStateError):
                action()


if __name__ == "__main__":
    unittest.main()
