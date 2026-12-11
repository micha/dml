"""Public read-only porcelain rejects writes before authoring or transport."""

from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import _incremental_sync as sync


class ReadonlyTests(unittest.TestCase):
    def test_readonly_open_never_extends_data_and_all_mutation_surfaces_reject(self):
        with TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            local, remote = root / "local", root / "remote"
            with dml.open(remote, create=True, default_branch=None):
                pass
            with dml.open(local, create=True) as repo:
                head = repo.refs.heads["main"]
                with head.dag("value") as dag:
                    dag.commit(1)
                repo.refs.tags["keep"] = head
                repo.remotes["origin"] = dml.FilesystemRemote(str(remote))
                origin = repo.remotes["origin"]
                origin.push(head)
                operation = origin.prepare(head, state=root / "saved")
            data = local / "data.mdb"
            before = data.read_bytes()
            with dml.open(local, read_only=True, map_size=1 << 35) as repo:
                self.assertTrue(repo.read_only)
                self.assertEqual(data.read_bytes(), before)
                head = repo.refs.heads["main"]
                origin = repo.remotes["origin"]
                self.assertTrue(repo.check().clean)
                self.assertGreater(repo.stats().commits, 0)
                self.assertEqual(repo.log(head)[0].id, head.id)
                self.assertEqual(head.commit["value"].value, 1)
                staging = repo.staging.inspect()
                mutations = {
                    "dag": lambda: head.dag("new"),
                    "merge": lambda: head.merge(head),
                    "head create": lambda: repo.refs.heads.__setitem__("copy", head),
                    "head delete": head.delete,
                    "tag create": lambda: repo.refs.tags.__setitem__("new", head),
                    "tag delete": lambda: repo.refs.tags.pop("keep"),
                    "index release": lambda: repo.refs.index.pop("missing", None),
                    "remote definition": lambda: repo.remotes.__setitem__("other", dml.FilesystemRemote(str(remote))),
                    "tracking release": lambda: repo.refs.remotes["origin"].heads.pop("main"),
                    "gc": repo.gc,
                    "receipt prune": lambda: repo.receipts.prune("missing", expected="0" * 64),
                    "receipt age": lambda: repo.receipts.prune_older_than("1s"),
                    "local staging": lambda: repo.staging.cleanup(expected=staging.token),
                    "push": lambda: origin.push(head),
                    "prepare": lambda: origin.prepare(head),
                    "batch": lambda: origin.push([head]),
                    "update": lambda: origin.update(push=[head]),
                    "fetch": origin.fetch,
                    "fetch one": origin.refs.heads["main"].fetch,
                    "pull": lambda: origin.pull(head),
                    "remote delete": lambda: origin.refs.heads.__delitem__("main"),
                    "remote gc": origin.gc,
                    "remote receipt prune": lambda: origin.receipts.prune("missing", expected="0" * 64),
                    "remote receipt age": lambda: origin.receipts.prune_older_than("1s"),
                    "remote staging": lambda: origin.staging.cleanup(expected="0" * 64),
                    "resume": lambda: operation.resume(repository=repo),
                }
                with patch.object(sync, "endpoint", side_effect=AssertionError("transport reached")):
                    for name, mutation in mutations.items():
                        with self.subTest(name=name), self.assertRaises(dml.InvalidStateError):
                            mutation()
                self.assertEqual(data.read_bytes(), before)
            with self.assertRaises(dml.InvalidStateError):
                dml.open(root / "missing", create=True, read_only=True)
            self.assertFalse((root / "missing").exists())
            self.assertEqual(data.read_bytes(), before)

    def test_readonly_boolean_validation(self):
        for value in (0, 1, None, "yes"):
            with self.subTest(value=value), self.assertRaises(dml.InvalidArgumentError):
                dml.open("unused", read_only=value)


if __name__ == "__main__":
    unittest.main()
