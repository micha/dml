"""Observe receipt CLI and real CAS lifecycle; Quint owns behavioral verdicts."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory

from daggerml import core, remotes
from daggerml import _incremental_sync as sync
from daggerml._sync_files import encoded
from fixture_streams import push_receipt, receipt_descriptors
from operation_fixtures import receipt, alter_scalar
from run_cli_workflow import DEFAULT_MAP_SIZE, Observer, seed, repo
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def updates_for(intent):
    return intent["updates"]


def native_token(intent, created_at):
    return push_receipt(updates_for(intent), intent["stream_sha256"], created_at).hex()


def workflow(o, backend):
    work = o.directory / backend
    work.mkdir()
    source, destination = work / "source", work / "remote"
    ids, _ = seed(source)
    o.aliases.update({value.hex(): name for name, value in ids.items()})
    if backend in ("filesystem", "ssh", "testnative"):
        with repo(destination, True):
            pass
    targets = {"filesystem": {"repository": str(destination)}, "ssh": {"host": "cli-fixture"},
               "testrepo": {"directory": str(destination)}, "testnative": {"directory": str(destination)},
               "testcas": {"directory": str(destination)}}
    with repo(source) as handle:
        remotes.add_remote(handle, b"upstream", backend.encode(), targets[backend])
    o.env["DML_TEST_CLI_SSH_REPO"] = str(destination)
    o.env["DML_TEST_CLI_SSH_LOG"] = str(work / "ssh.jsonl")
    metadata = destination / ("state.json" if backend == "testrepo" else "objects/metadata.json")
    native = backend in ("filesystem", "ssh", "testnative")
    # Repository wire receipts use DMLP even when this independent fixture
    # stores its opaque repository state in JSON. Only CAS tokens use JSON.
    wire_native_receipts = backend != "testcas"
    watch = [destination] if native else []
    def snapshot():
        if native:
            rows = {}
            for line in o.inventory([destination])[0].splitlines():
                key, value = line.split()
                name = bytes.fromhex(key.decode()).decode("ascii")
                rows[name.replace("meta/push-receipts/", "receipts/", 1)] = value.decode()
            size = 0
            files = destination / ".dml-incremental-sync-v1"
        else:
            state = json.loads(metadata.read_bytes()) if metadata.exists() else {}
            rows = {}
            for key, value in state.items():
                if key in ("heads", "receipts"):
                    rows.update({key + "/" + name: encoded(item).hex() for name, item in value.items()})
                else:
                    rows[key] = encoded(value).hex()
            size = metadata.stat().st_size if metadata.exists() else 0
            files = destination / "objects"
        immutable = {str(path.relative_to(files)): hashlib.sha256(path.read_bytes()).hexdigest()
                     for path in files.rglob("*") if path.is_file() and path != metadata}
        return rows, size, immutable
    def observe(label, operands, local=False, **kwargs):
        if backend == "testnative" and not local:
            # Windows LMDB can resize data.mdb on open. Match this fixture's
            # explicit map capacity to CLI/seed/observer opens, including reads.
            kwargs["globals"] = ("--runtime-option", f"map_size={DEFAULT_MAP_SIZE}",
                                 *kwargs.get("globals", ()))
        state_watch = kwargs.get("state_watch")
        def state_files():
            return {str(path.relative_to(state_watch)): hashlib.sha256(path.read_bytes()).hexdigest()
                    for path in state_watch.rglob("*") if path.is_file()} if state_watch else {}
        saved_before = state_files()
        before, size_before, files_before = snapshot()
        row = o.observe(backend + "-" + label, ["receipt", *operands] if not label.startswith("push") and label not in ("lookup", "retry", "gc-live-damage") else operands,
                        destination if local else source, watch=watch,
                        metadata_watch=None if native else metadata, **kwargs)
        row["output"] = [bytes.fromhex(value).decode("utf-8").replace('"', '') for value in row["output"]]
        after, size_after, files_after = snapshot()
        saved_after = state_files()
        lifecycle, lifecycle_valid = "", True
        if state_watch:
            value = json.loads((state_watch / "lifecycle.json").read_bytes())
            lifecycle = value.get("stage", "")
            saved_intent = json.loads((state_watch / "intent.json").read_bytes())
            lifecycle_valid = (value.keys() == {"profile", "version", "intent_sha256", "stage"}
                               and value["profile"] == "dml-operation-state-v1" and value["version"] == 1
                               and value["intent_sha256"] == hashlib.sha256(encoded(saved_intent)).hexdigest())
        row.update(backend=backend, scenario=label,
                   statePathsChanged=sorted(key for key in saved_before.keys() | saved_after.keys()
                                            if saved_before.get(key) != saved_after.get(key)),
                   stateLifecycle=lifecycle, lifecycleValid=lifecycle_valid,
                   removed=[o.normalize(key + "=" + before[key]) for key in sorted(before.keys() - after.keys())],
                   added=sorted(after.keys() - before.keys()),
                   modified=sorted(key for key in before.keys() & after.keys() if before[key] != after[key]),
                   filesChanged=sorted(key for key in files_before.keys() | files_after.keys()
                                       if files_before.get(key) != files_after.get(key)),
                   metadataBefore=size_before, metadataAfter=size_after)
        return row
    state = work / "first-state"
    push = ["push", "upstream", "review", "--source-id", ids["base"].hex(), "--expected", "absent",
            "--operation-id", "first", "--state", state]
    observe("push", push)
    intent = sync.load_state(state)
    def stamp(name):
        if native:
            value = bytes.fromhex(snapshot()[0]["receipts/" + name])
            return int.from_bytes(value[8:16], "little")
        return json.loads(metadata.read_bytes())["receipts"][name]["created_at"]
    first_stamp = stamp("first")
    token = native_token(intent, first_stamp) if wire_native_receipts else encoded(receipt(intent, first_stamp)).hex()
    stored_token = token if native else encoded(receipt(intent, first_stamp)).hex()
    # Timestamp is an observation; exact wire and storage receipt bytes are
    # independently reconstructed from saved input, not CLI inspection. The
    # opaque repository fixture has distinct wire/storage representations.
    o.aliases = {token: "token-first", stored_token: "token-first", **o.aliases,
                 hashlib.sha256(receipt_descriptors(updates_for(intent))).hexdigest(): "updates-first"}
    if intent["stream_sha256"] is not None: o.aliases[intent["stream_sha256"]] = "stream-base"
    def normalize_stamp(row):
        row["output"] = ["created_at=epoch" if item.startswith("created_at=") else
                         "[0].created_at=epoch" if item.startswith("[0].created_at=") else item for item in row["output"]]
        return row
    if backend in ("testrepo", "testnative"):
        options = ("--runtime-option", "receipts=false")
        observe("unsupported-list", ["list", "--remote", "upstream"], globals=options)
        observe("unsupported-inspect", ["inspect", "first", "--remote", "upstream"], globals=options)
        observe("unsupported-prune", ["prune", "first", "--remote", "upstream", "--expected", token], globals=options)
    normalize_stamp(observe("list", ["list", "--remote", "upstream"]))
    normalize_stamp(observe("inspect", ["inspect", "first", "--remote", "upstream"]))
    if native:
        normalize_stamp(observe("local-inspect", ["inspect", "first"], local=True))
    wrong_intent = alter_scalar(intent, **({"expected": ids["side"].hex()} if backend == "testcas"
                                         else {"stream_sha256": "0" * 64}))
    wrong = native_token(wrong_intent, first_stamp) if wire_native_receipts else encoded(receipt(wrong_intent, first_stamp)).hex()
    observe("stale", ["prune", "first", "--remote", "upstream", "--expected", wrong])
    observe("unguarded", ["prune", "first", "--remote", "upstream"])
    observe("bad-token", ["prune", "first", "--remote", "upstream", "--expected", "zz"])
    # Same-tip new operation: neighboring identity must survive exact prune.
    observe("push-neighbor", ["push", "upstream", "review", "--source-id", ids["base"].hex(),
             "--expected", ids["base"].hex(), "--operation-id", "neighbor", "--state", work / "neighbor-state"])
    if backend == "testcas":
        observe("concurrent", ["prune", "first", "--remote", "upstream", "--expected", token],
                globals=("--runtime-option", 'fault="cas-concurrent-receipt"'))
    if backend in ("testrepo", "testcas"):
        observe("unknown-before", ["prune", "first", "--remote", "upstream", "--expected", token],
                globals=("--runtime-option", 'fault="crash-before-publish"'))
        normalize_stamp(observe("recover-before", ["inspect", "first", "--remote", "upstream"]))
        observe("unknown", ["prune", "first", "--remote", "upstream", "--expected", token],
                globals=("--runtime-option", 'fault="crash-after-publish"'))
    else:
        observe("prune", ["prune", "first", "--remote", "upstream", "--expected", token])
    observe("absent", ["inspect", "first", "--remote", "upstream"])
    observe("repeat", ["prune", "first", "--remote", "upstream", "--expected", token])
    shutil.rmtree(state / "data")
    observe("lookup", ["lookup", "--state", state], state_watch=state)
    # Absence does not infer original failure: no receipt and no saved payload
    # cannot acknowledge/recover that original publication automatically.
    observe("retry", ["resume", "--state", state], state_watch=state)
    neighbor = sync.load_state(work / "neighbor-state")
    neighbor_stamp = stamp("neighbor")
    neighbor_token = native_token(neighbor, neighbor_stamp) if wire_native_receipts else encoded(receipt(neighbor, neighbor_stamp)).hex()
    stored_neighbor_token = neighbor_token if native else encoded(receipt(neighbor, neighbor_stamp)).hex()
    o.aliases = {neighbor_token: "token-neighbor", stored_neighbor_token: "token-neighbor", **o.aliases,
                 hashlib.sha256(receipt_descriptors(updates_for(neighbor))).hexdigest(): "updates-neighbor"}
    normalize_stamp(observe("neighbor", ["inspect", "neighbor", "--remote", "upstream"]))
    if backend == "testcas":
        # Exercise the real metadata ceiling, then reclaim enough capacity for
        # a same-tip publication. These are fixture-owned external setup rows.
        packed = json.loads(metadata.read_bytes())
        capacity_intent = alter_scalar(intent, expected=ids["base"].hex(), operation_id="capacity", local=None)
        for index in range((1 << 20) // len(encoded(receipt(capacity_intent, first_stamp))) + 1):
            name = f"bulk{index:04d}"
            packed["receipts"][name] = receipt({**capacity_intent, "operation_id": name}, first_stamp)
        while len(encoded(packed)) > (1 << 20):
            packed["receipts"].pop(next(reversed(packed["receipts"])))
        # Match the prospective receipt size exactly (8-character ID and
        # captured present guard). One exact prune therefore always frees
        # enough capacity, independently of the remaining metadata slack.
        candidate = receipt(capacity_intent, first_stamp)
        full = {**packed, "receipts": {**packed["receipts"], "capacity": candidate}}
        reclaimed = {**packed, "receipts": {name: value for name, value in full["receipts"].items() if name != "bulk0000"}}
        assert len(encoded(full)) > (1 << 20) and len(encoded(reclaimed)) <= (1 << 20)
        metadata.write_bytes(encoded(packed))
        bulk_token = encoded(packed["receipts"]["bulk0000"]).hex()
        o.aliases = {bulk_token: "token-bulk", **o.aliases}
        observe("push-capacity", ["push", "upstream", "review", "--source-id", ids["base"].hex(),
                "--expected", ids["base"].hex(), "--operation-id", "capacity", "--state", work / "capacity"])
        observe("capacity-prune", ["prune", "bulk0000", "--remote", "upstream", "--expected", bulk_token])
        observe("push-capacity-reclaimed", ["resume", "--state", work / "capacity"])
        # Historical receipts retain nothing. An unrelated absent historical
        # target must not block publication or become a GC retention root.
        before = json.loads(metadata.read_bytes())
        # Reset only our synthetic capacity fixture between independent cases.
        before["receipts"] = {name: value for name, value in before["receipts"].items()
                              if not name.startswith("bulk")}
        historical = receipt(alter_scalar(intent, operation_id="historical", root="1" * 32), first_stamp)
        before["receipts"]["historical"] = historical
        metadata.write_bytes(encoded(before))
        historical_token = encoded(historical).hex()
        o.aliases = {historical_token: "token-historical", **o.aliases}
        candidate = ["push", "upstream", "review", "--source-id", ids["merge"].hex(),
                     "--expected", ids["base"].hex(), "--operation-id", "candidate", "--state", work / "candidate"]
        observe("push-history-unretained", candidate)
        observe("release", ["prune", "historical", "--remote", "upstream", "--expected", historical_token])
        observe("push-after-prune", ["resume", "--state", work / "candidate"])
        # A hot verified index does not certify remote body presence. GC must
        # independently HEAD every catalogued pack even after historical reuse.
        live = json.loads(metadata.read_bytes())["packs"]
        (destination / "objects/packs" / next(iter(live))).unlink()
        observe("gc-live-damage", ["gc", "--inspect", "--remote", "upstream"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    for name in ("testrepo", "testcas", "testnative", "ssh"):
        parser.add_argument("--" + name + "-exe", type=Path, required=True)
    parser.add_argument("--dml", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner = args.scanner.absolute()
    args.dml = args.dml.absolute() if args.dml else None
    with TemporaryDirectory(prefix="dml-receipt-workflow-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        executables = directory / "bin"
        executables.mkdir()
        for name in ("testrepo", "testcas", "testnative", "ssh"):
            source = getattr(args, name + "_exe")
            target = "ssh" if name == "ssh" else "dml-remote-" + name
            shutil.copy2(source, executables / (target + (".exe" if os.name == "nt" else "")))
        o = Observer(directory, args)
        o.env.update(PATH=str(executables) + os.pathsep + os.environ["PATH"],
                     DML_TEST_ADAPTER_PYTHON=sys.executable,
                     DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute()),
                     DML_TEST_NATIVE_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_native_fixture.py").absolute()),
                     DML_TEST_PYTHON=sys.executable,
                     DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("cli_ssh_fixture.py").absolute()))
        # Native launcher selects its separate fixture using this existing env.
        for backend in ("filesystem", "ssh", "testrepo", "testnative", "testcas"):
            if backend == "testnative":
                o.env["DML_TEST_ADAPTER_FIXTURE"] = str(Path(__file__).with_name("remote_adapter_native_fixture.py").absolute())
            elif backend == "testcas":
                o.env["DML_TEST_ADAPTER_FIXTURE"] = str(Path(__file__).with_name("remote_adapter_fixture.py").absolute())
            workflow(o, backend)
        observations = [{"attempts": o.rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in o.rows]], observations, verdicts)
    print(f"guarded push receipts: {len(o.rows)} subprocess observations accepted by Quint")


if __name__ == "__main__":
    main()
