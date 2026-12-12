"""Independent operation-v1 vectors for the native codec and binding boundary."""

import copy
import hashlib
import json
import os
import sys
import unittest

from daggerml import core

HASH = "01" * 32
ID = "01" * 16
OTHER = "02" * 16


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def row(kind="head", name="main", op="put", expected=None, target=ID):
    return dict(kind=kind, name=name, op=op, expected=expected, target=target)


def intent(rows=None, *, action="push", local=False, named=False):
    rows = [row()] if rows is None else rows
    pointers = [dict(ref_kind=kind, root=root, stream_sha256=HASH, manifest_sha256=HASH)
                for kind, root in sorted({(r["kind"], r["target"]) for r in rows if r["target"] is not None})]
    target = {"backend": "plugin", "label": "x"}
    value = dict(profile="dml-sync-operation-v1", version=1, action=action,
                 target=target, operation_id="op", updates=rows,
                 roots=sorted({r["target"] for r in rows if r["target"] is not None}),
                 pointers=pointers, stream_sha256=HASH, manifest_sha256=HASH, local=None)
    if local or action == "fetch":
        value["local"] = dict(repository=os.path.abspath("repository"), repository_identity=HASH,
                              remote_name="origin" if named else "upstream" if action == "fetch" else None,
                              definition={"backend": "plugin", "target": {"label": "x"}} if named else None,
                              tracking_expected=[{k: r[k] for k in ("kind", "name", "expected")} for r in rows],
                              owned_directory=None)
    return value


class OperationBindingTests(unittest.TestCase):
    def canonical(self, kind, value):
        result = core.operation_canonicalize(kind, encoded(value))
        self.assertEqual(core.operation_canonicalize(kind, result, True), result)
        return result

    def rejected(self, value, kind="intent"):
        with self.assertRaises(core.Error):
            core.operation_canonicalize(kind, encoded(value))

    def test_current_single_tag_force_fetch_delete_and_batch_vectors(self):
        vectors = [intent(), intent([row("tag")]),
                   intent([row(op="force_put", expected=OTHER)]),
                   intent([row(op="delete", expected=ID, target=None)]),
                   intent([row("tag", expected=OTHER)], action="fetch"),
                   intent(local=True), intent(local=True, named=True),
                   intent([row("head", "a"), row("tag", "a"), row("head", "b", target=OTHER)], local=True)]
        for value in vectors:
            with self.subTest(value=value):
                expected = copy.deepcopy(value)
                expected["updates"].sort(key=lambda r: (r["kind"], r["name"]))
                if expected["local"] is not None:
                    expected["local"]["tracking_expected"].sort(key=lambda r: (r["kind"], r["name"]))
                actual = self.canonical("intent", value)
                self.assertEqual(actual, encoded(expected))
                self.assertEqual(core.operation_digest(encoded(value)), hashlib.sha256(actual).digest())
        value = intent(local=True)
        value["local"]["owned_directory"] = {"path": os.path.abspath("owned"), "identity": HASH}
        self.assertEqual(self.canonical("intent", value), encoded(value))

    def test_installed_c_digest_vector(self):
        value = intent()
        root = "0123456789abcdef" * 2
        digest = "0123456789abcdef" * 4
        value["updates"][0]["target"] = root
        value["roots"] = [root]
        value["pointers"][0].update(root=root, stream_sha256=digest, manifest_sha256=digest)
        value.update(stream_sha256=digest, manifest_sha256=digest)
        expected = bytes.fromhex("a40b8067769ed574655337b1ec4388df78f6b4f0c8113b27dea93c902e187116")
        self.assertEqual(hashlib.sha256(encoded(value)).digest(), expected)
        self.assertEqual(core.operation_digest(encoded(value)), expected)

    def test_array_normalization_and_strict_stored_order(self):
        value = intent([row("tag", "z", target=OTHER), row("head", "b"), row("head", "a")], local=True)
        value["roots"].reverse()
        value["pointers"].reverse()
        result = json.loads(self.canonical("intent", value))
        self.assertEqual([r["name"] for r in result["updates"]], ["a", "b", "z"])
        self.assertEqual([r["name"] for r in result["local"]["tracking_expected"]], ["a", "b", "z"])
        self.assertEqual(result["roots"], [ID, OTHER])
        self.assertEqual(result["pointers"], sorted(value["pointers"], key=lambda p: (p["ref_kind"], p["root"])))
        with self.assertRaises(core.Error):
            core.operation_canonicalize("intent", encoded(value), True)
        with self.assertRaises(core.Error):
            core.operation_canonicalize("intent", b" " + encoded(result), True)
        self.assertEqual(core.operation_digest(encoded(value)), core.operation_digest(encoded(result)))

    def test_exact_schemas_and_no_historical_profiles(self):
        for key in intent():
            value = intent()
            del value[key]
            self.rejected(value)
        value = intent()
        value["extra"] = None
        self.rejected(value)
        for profile in ("dml-incremental-sync-v1", "dml-incremental-tags-v1", "dml-atomic-sync-v1", None):
            value = intent(); value["profile"] = profile
            self.rejected(value)
        for version in (True, 1.0, 0, 2, "1"):
            value = intent(); value["version"] = version
            self.rejected(value)
        for value in ({"version": 1}, {"version": 2}, [], None):
            self.rejected(value)

    def test_descriptor_root_pointer_and_target_rejection(self):
        changes = [lambda v: v["updates"][0].pop("kind"),
                   lambda v: v["updates"][0].update(kind="HEAD"),
                   lambda v: v["updates"][0].update(op="force_put"),
                   lambda v: v["updates"][0].update(op="delete"),
                   lambda v: v["updates"][0].update(target=ID.upper().replace("01", "AB")),
                   lambda v: v["updates"][0].update(name="bad/name"),
                   lambda v: v["updates"].append(copy.deepcopy(v["updates"][0])),
                   lambda v: v.update(updates=[]),
                   lambda v: v.update(roots=[]),
                   lambda v: v["roots"].append(ID),
                   lambda v: v["pointers"].clear(),
                   lambda v: v["pointers"].append(copy.deepcopy(v["pointers"][0])),
                   lambda v: v["pointers"][0].update(ref_kind="tag"),
                   lambda v: v["pointers"][0].update(root=OTHER),
                   lambda v: v["pointers"][0].update(stream_sha256="x" * 64),
                   lambda v: v["pointers"][0].update(stream_sha256="02" * 32),
                   lambda v: v["pointers"][0].update(manifest_sha256="02" * 32),
                   lambda v: v["target"].pop("backend"),
                   lambda v: v["target"].update(nested={"CrEdEnTiAlS": "secret"}),
                   lambda v: v["target"].update(label="x" * 4096)]
        for change in changes:
            value = intent(); change(value)
            with self.subTest(value=value): self.rejected(value)
        value = intent([row("head", target=ID), row("tag", target=ID), row("head", "other", target=OTHER)])
        value["pointers"][-1]["manifest_sha256"] = "02" * 32
        self.rejected(value)
        self.rejected(intent([row("tag", expected=ID)]))
        self.rejected(intent([row(op="force_put", expected=OTHER)], action="fetch"))
        value = intent(action="fetch"); value["local"] = None
        self.rejected(value)
        value = intent(action="fetch"); value["local"]["remote_name"] = None
        self.rejected(value)

    def test_local_definition_and_guard_identity(self):
        changes = [lambda l: l.update(repository="relative"),
                   lambda l: l.update(repository_identity="x" * 64),
                   lambda l: l.update(remote_name=None),
                   lambda l: l["definition"]["target"].update(label="changed"),
                   lambda l: l.update(tracking_expected=[]),
                   lambda l: l["tracking_expected"][0].update(kind="tag"),
                   lambda l: l["tracking_expected"][0].update(expected=OTHER),
                   lambda l: l.update(owned_directory={"path": os.path.abspath("owned"), "device": 1, "inode": 2})]
        for change in changes:
            value = intent(local=True, named=True); change(value["local"])
            with self.subTest(value=value): self.rejected(value)
        value = intent(action="fetch")
        value["local"]["remote_name"] = "explicit-tracking-label"
        self.canonical("intent", value)
        # Tag publication is absent-only remotely, but may CAS existing tracking.
        value = intent([row("tag")], local=True)
        value["local"]["tracking_expected"][0]["expected"] = OTHER
        self.canonical("intent", value)

    def test_seal_binding_marker_and_receipt_schemas(self):
        seal = dict(profile="dml-operation-seal-v1", version=1, intent_sha256=HASH)
        binding = dict(profile="dml-operation-binding-v1", version=1, intent_sha256=HASH,
                       receiver_identity=HASH, destination_identity=None)
        for kind, value in (("seal", seal), ("binding", binding)):
            self.assertEqual(self.canonical(kind, value), encoded(value))
            for field in value:
                altered = dict(value); del altered[field]
                self.rejected(altered, kind)
        binding["destination_identity"] = HASH
        self.canonical("binding", binding)
        for stage in ("attempt", "acknowledged", "completed", "pre_mutation_failed", "paused", "outcome_unknown"):
            marker = dict(profile="dml-operation-state-v1", version=1, intent_sha256=HASH, stage=stage)
            self.assertEqual(self.canonical("state", marker), encoded(marker))
        marker["stage"] = "success"
        self.rejected(marker, "state")
        receipt = dict(intent=intent(), created_at=(1 << 64) - 1)
        self.assertEqual(self.canonical("receipt", receipt), encoded(receipt))
        for created in (-1, 1 << 64, True, 1.0, "1"):
            receipt["created_at"] = created
            self.rejected(receipt, "receipt")
        for value in (intent(local=True), intent(action="fetch")):
            self.rejected(dict(intent=value, created_at=1), "receipt")

    def test_exact_document_bounds(self):
        value = intent(local=True)
        value["local"]["repository"] += "x" * (core.OPERATION_MAX_SIZE - len(encoded(value)))
        raw = encoded(value)
        self.assertEqual(len(raw), core.OPERATION_MAX_SIZE)
        self.assertEqual(core.operation_canonicalize("intent", raw, True), raw)
        with self.assertRaises(core.Error) as caught:
            core.operation_canonicalize("intent", raw + b" ")
        self.assertEqual(caught.exception.args[0], "invalid_bounds")
        seal = encoded(dict(profile="dml-operation-seal-v1", version=1, intent_sha256=HASH))
        padded = seal + b" " * (core.OPERATION_MARKER_MAX_SIZE - len(seal))
        self.assertEqual(len(padded), 4096)
        self.assertEqual(core.operation_canonicalize("seal", padded), seal)
        with self.assertRaises(core.Error):
            core.operation_canonicalize("seal", padded, True)
        with self.assertRaises(core.Error) as caught:
            core.operation_canonicalize("seal", padded + b" ")
        self.assertEqual(caught.exception.args[0], "invalid_bounds")

    def test_bounds_and_binding_arguments(self):
        self.assertEqual(core.OPERATION_MAX_SIZE, 256 << 10)
        self.assertEqual(core.OPERATION_MARKER_MAX_SIZE, 4096)
        value = intent([row(name=f"n{i}") for i in range(256)])
        self.canonical("intent", value)
        value["updates"].append(row(name="overflow"))
        self.rejected(value)
        for kind, maximum in (("intent", core.OPERATION_MAX_SIZE), ("seal", 4096)):
            with self.assertRaises(core.Error) as caught:
                core.operation_canonicalize(kind, b" " * (maximum + 1))
            self.assertEqual(caught.exception.args[0], "invalid_bounds")
        with self.assertRaises(ValueError): core.operation_canonicalize("historical", b"{}")
        with self.assertRaises(TypeError): core.operation_canonicalize("intent", encoded(intent()), 1)
        with self.assertRaises(TypeError): core.operation_digest("not bytes")
        for data in (b'{"a":1,"a":2}', b"null", b"[]", b"NaN", b'"\\ud800"'):
            with self.assertRaises(core.Error): core.operation_canonicalize("intent", data)


def allocation_sweep():
    import _testcapi
    value = intent(local=True, named=True)
    raw = encoded(value)
    calls = [(core.operation_canonicalize, ("intent", raw), False),
             (core.operation_digest, (raw,), False),
             (core.operation_canonicalize, ("receipt", encoded({"intent": intent(), "created_at": 1})), False),
             (core.operation_canonicalize, ("seal", encoded(dict(profile="dml-operation-seal-v1", version=1, intent_sha256=HASH))), False),
             (core.operation_canonicalize, ("binding", encoded(dict(profile="dml-operation-binding-v1", version=1,
                 intent_sha256=HASH, receiver_identity=HASH, destination_identity=None))), False),
             (core.operation_canonicalize, ("state", encoded(dict(profile="dml-operation-state-v1", version=1,
                 intent_sha256=HASH, stage="paused"))), False),
             (core.operation_canonicalize, ("intent", b"{}"), True),
             (core.operation_digest, (b"{}",), True)]
    for query, args, invalid in calls:
        expected = None if invalid else query(*args)
        failures = 0
        for position in range(128):
            failed = rejected = False
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = query(*args)
            except MemoryError:
                failed = True
            except core.Error:
                if not invalid:
                    raise
                rejected = True
            finally:
                _testcapi.remove_mem_hooks()
            if failed:
                failures += 1
            elif invalid:
                assert rejected
            else:
                assert result == expected
        assert failures > 0
        if not invalid:
            assert query(*args) == expected
        print(f"{query.__name__} ({'invalid' if invalid else 'valid'}): {failures} allocation failures; recovery passed")


def memory_sweep():
    import gc
    import tracemalloc
    raw = encoded(intent(local=True, named=True))
    stored = encoded({"intent": intent(), "created_at": 1})
    expected = core.operation_canonicalize("intent", raw)
    digest = hashlib.sha256(expected).digest()
    def exercise():
        for _ in range(1000):
            assert core.operation_canonicalize("intent", raw) == expected
            assert core.operation_canonicalize("receipt", stored, True) == stored
            assert core.operation_digest(raw) == digest
            for query, args in ((core.operation_canonicalize, ("intent", b"{}")),
                                (core.operation_digest, (b"{}",))):
                try:
                    query(*args)
                except core.Error:
                    pass
                else:
                    raise AssertionError("invalid operation accepted")
    exercise()
    gc.collect()
    tracemalloc.start()
    exercise()
    gc.collect()
    before = tracemalloc.get_traced_memory()[0]
    for _ in range(3):
        exercise()
        gc.collect()
    after, peak = tracemalloc.get_traced_memory()
    tracemalloc.stop()
    assert after - before <= 4096, (before, after, peak)
    print(f"operation binding memory: retained delta {after-before} bytes; peak {peak} bytes; 15000 final scoped calls")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()
