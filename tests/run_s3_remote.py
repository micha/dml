"""Replay S3 application histories; Quint judges native and object-store observations."""

import argparse
from contextlib import nullcontext
from dataclasses import replace
from hashlib import sha256
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from daggerml import core, s3_transfer

from run_filesystem_sync import FilesystemHistory
from recorded_call_fixtures import transaction
from run_histories import (
    absolute_path, add_quint_arguments, check_verdicts, evaluate, quint_command, read_histories, replay_history,
)
from s3_fixture import BUCKET, METADATA, PREFIX, REGION, Store, blob_key


def alternate_order(bundle):
    """Reorder independent datum frames in a topological order for these literal DAGs."""
    offset = 28
    frames = []
    while offset < len(bundle):
        kind = int.from_bytes(bundle[offset:offset + 2], "little")
        size = int.from_bytes(bundle[offset + 4:offset + 8], "little")
        end = offset + 24 + size
        frames.append((kind, offset, bundle[offset:end]))
        offset = end
    frames.sort(key=lambda row: (row[0], -row[1] if row[0] == 2 else row[1]))
    return bundle[:28] + b"".join(frame for _, _, frame in frames)


def describe_result(call):
    try:
        result = call()
    except s3_transfer.S3Error as error:
        return [error.status, ""]
    return ["ok", result.hex() if result is not None else ""]


class History(FilesystemHistory):
    def __init__(self, directory, scanner):
        super().__init__(directory, None, scanner)
        self.store = Store(directory / "objects")
        self.bundles = {}
        self.operations = {name: getattr(self, f"step_{name}") for name in (
            "seed", "alternate", "push", "receive", "receipt", "tip", "fetch", "inspect", "race", "fault", "retire",
        )}

    def remote(self):
        return s3_transfer.S3Remote(BUCKET, PREFIX, region=REGION, _client=self.store)

    def expected(self, name):
        return None if name == "absent" else self.ids[name]

    def intent(self, ref, alias, expected, operation_id):
        body = self.bundles[alias]
        return s3_transfer.PushIntent(ref, self.expected(expected), self.ids[alias], sha256(body).hexdigest(), operation_id)

    def inventory_local(self):
        return self.snapshot(self.repo("sender"), self.repo("receiver"), committed=True)

    def observe(self, op, args, call, *, alias=None):
        old = self.store.snapshot()
        before_source, before_dest = self.inventory_local()
        self.store.requests.clear()
        result, nested, rows = call()
        new = self.store.snapshot()
        source, dest = self.inventory_local()
        raw = new.get("metadata.json")
        table = "missing"
        heads, receipts = [], []
        if raw is not None:
            try:
                data = json.loads(raw)
                if set(data) != {"version", "heads", "receipts"}:
                    raise ValueError("unexpected metadata fields")
                table = str(data["version"])
                heads = [[name, head["root"], head["sha256"], ":".join(sorted(head))]
                         for name, head in sorted(data["heads"].items())]
                receipts = [[key, entry["profile"], entry["ref"],
                             "null" if entry["expected"] is None else entry["expected"], entry["root"], entry["sha256"],
                             ":".join(sorted(entry))] for key, entry in sorted(data["receipts"].items())]
            except (ValueError, TypeError, KeyError, AttributeError):
                table = "invalid"
        blob_rows = [[name.removesuffix(".dmlb"), sha256(body).hexdigest()]
                     for name, body in sorted(new.items()) if name != "metadata.json"]
        return {"op": op, "args": list(args), "result": result, "nested": nested, "rows": rows,
                "sample": [self.ids[alias].hex(), sha256(self.bundles[alias]).hexdigest()] if alias else [],
                "source": self.change([before_source], [source]), "destination": self.change([before_dest], [dest]),
                "metadataChanged": old.get("metadata.json") != raw, "table": table,
                "heads": heads, "receipts": receipts, "blobs": blob_rows, "requests": self.store.requests.copy()}

    @staticmethod
    def simple(call):
        return describe_result(call), [], []

    def step_seed(self, role, ref, alias, value, *parents):
        def seed():
            self.seed(role, ref, alias, value, *parents)
            repo = core.repo_open(self.repo(role), False)
            try:
                self.bundles[alias] = core.repo_export_ref(repo, ref.encode("ascii"))
            finally:
                core.repo_close(repo)
            return ["ok", ""], [], []
        return self.observe("seed", (role, ref, alias, value, *parents), seed, alias=alias)

    def step_alternate(self, alias, original):
        def alternate():
            self.bundles[alias] = alternate_order(self.bundles[original])
            self.ids[alias] = self.ids[original]
            return ["ok", ""], [], []
        return self.observe("alternate", (alias, original), alternate, alias=alias)

    def step_push(self, ref, alias, expected):
        return self.observe("push", (ref, alias, expected), lambda: self.simple(
            lambda: self.remote().push(ref, self.expected(expected), self.bundles[alias])))

    def step_receive(self, ref, alias, expected, operation_id, mode):
        body = self.bundles[alias]
        intent = self.intent(ref, alias, expected, operation_id)
        if mode == "wrong_digest":
            intent = replace(intent, sha256="00" * 32)
        elif mode == "wrong_root":
            intent = replace(intent, root=b"\x00" * 16)
        elif mode == "bad_bundle":
            body = body[:-1]
            intent = replace(intent, sha256=sha256(body).hexdigest())
        elif mode == "lost_upload":
            self.store.upload_fault = True
        elif mode != "plain":
            self.store.publish_fault = mode
        return self.observe("receive", (ref, alias, expected, operation_id, mode),
                            lambda: self.simple(lambda: self.remote().push_receipt(intent, body)))

    def step_receipt(self, ref, alias, expected, operation_id):
        intent = self.intent(ref, alias, expected, operation_id)
        return self.observe("receipt", (ref, alias, expected, operation_id),
                            lambda: self.simple(lambda: self.remote().lookup_receipt(intent)))

    def step_tip(self, ref):
        return self.observe("tip", (ref,), lambda: self.simple(lambda: self.remote().tip(ref)))

    def step_fetch(self, ref, source, label, expected):
        return self.observe("fetch", (ref, source, label, expected), lambda: self.simple(lambda: self.remote().fetch(
            ref, self.ids[source], self.repo("receiver"), label, self.expected(expected))))

    def step_inspect(self, ref, label):
        def inspect():
            try:
                with transaction(self.repo("receiver")) as txn:
                    tip = (core.txn_tracking_ref_get(txn, label.encode(), ref.encode()) if label
                           else core.txn_ref_get(txn, ref.encode()))
                    return ["ok", tip.hex()], [], self.lineage(txn, tip)
            except core.Error as error:
                return [error.args[0], ""], [], []
        return self.observe("inspect", (ref, label), inspect)

    def step_race(self, ref, alias, expected, operation_id, other_ref, other_alias, other_id):
        outer = self.intent(ref, alias, expected, operation_id)
        inner = self.intent(other_ref, other_alias, expected, other_id)
        nested = []

        def before_publish():
            # Interleave an independent client's receipt lookup and publication
            # after staging but before the outer conditional PUT is evaluated.
            observer = self.remote()
            nested.extend(describe_result(lambda: observer.lookup_receipt(outer)))
            nested.extend(describe_result(lambda: observer.push_receipt(inner, self.bundles[other_alias])))

        self.store.before_publish = before_publish

        def race():
            result = describe_result(lambda: self.remote().push_receipt(outer, self.bundles[alias]))
            return result, nested, []
        return self.observe("race", (ref, alias, expected, operation_id, other_ref, other_alias, other_id), race)

    def step_retire(self):
        def retire():
            self.repo("sender").rename(self.directory / "retired-sender")
            return ["ok", ""], [], []
        return self.observe("retire", (), retire)

    def step_fault(self, mode, alias):
        def inject():
            key = blob_key(sha256(self.bundles[alias]).hexdigest()) if alias else METADATA
            if mode == "drop":
                self.store.path(key).unlink()
            elif mode == "digest":
                body = self.store.path(key).read_bytes()
                self.store.replace(key, body[:-1] + bytes([body[-1] ^ 1]))
            elif mode in ("root", "native"):
                metadata = json.loads(self.store.path(METADATA).read_bytes())
                digest = sha256(self.bundles[alias]).hexdigest()
                if mode == "native":
                    damaged = self.bundles[alias][:-1]
                    digest = sha256(damaged).hexdigest()
                    self.store.replace(blob_key(digest), damaged)
                metadata["heads"]["main"]["sha256"] = digest
                self.store.replace(METADATA, json.dumps(metadata).encode("ascii"))
            elif mode == "duplicate":
                self.store.replace(METADATA, b'{"version":1,"version":1,"heads":{},"receipts":{}}')
            elif mode == "oversize":
                self.store.replace(METADATA, b" " * (1024 * 1024 + 1))
            else:
                self.store.read_faults[key] = mode
            return ["ok", ""], [], []
        return self.observe("fault", (mode, alias), inject)


class Workflows:
    def __init__(self, scanner):
        self.scanner = scanner

    def history(self, directory):
        return nullcontext(History(directory, self.scanner))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    for name in ("scanner", "histories", "rules"):
        parser.add_argument(name, type=absolute_path)
    args = parser.parse_args()
    quint = quint_command(args)
    with TemporaryDirectory(prefix="dml-s3-remote-") as tmp:
        directory = Path(tmp)
        histories = read_histories(quint, args.histories, directory / "histories.itf.json", ["init"])
        fixture = Workflows(args.scanner)
        evidence = [{**replay_history(fixture, directory / f"history-{i}", history), "scenario": i}
                    for i, history in enumerate(histories)]
        state = evaluate(quint, args.rules, directory, evidence, [args.histories])
        check_verdicts(histories, evidence, state)


if __name__ == "__main__":
    try:
        main()
    except (OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"S3 workflow replay failed: {error}") from error
