"""Observe guarded remote CLI deletion; Quint owns all behavioral verdicts."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core, remotes
from daggerml._sync_files import encoded
from native_stream_helpers import export_commit, import_expected, import_tracking
from run_cli_workflow import DEFAULT_MAP_SIZE, Observer, repo, seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def workflow(o, backend, attempts):
    work = o.directory / backend
    work.mkdir()
    producer, local, destination = (work / name for name in ("producer", "local", "remote"))
    ids, stream = seed(producer)
    o.aliases.update({value.hex(): name for name, value in ids.items()})
    native = backend in ("filesystem", "ssh", "testnative")
    if native:
        with repo(destination, True):
            pass
    targets = {"filesystem": {"repository": str(destination)}, "ssh": {"host": "cli-fixture"},
               "testrepo": {"directory": str(destination)}, "testnative": {"directory": str(destination)},
               "testcas": {"directory": str(destination)}}
    with repo(producer) as handle:
        side_stream = export_commit(handle, ids["side"])
    with repo(local, True) as handle:
        # Existing heads and tracking remain isolated from remote deletion.
        import_expected(handle, side_stream, b"local", None)
    for path in (producer, local):
        with repo(path) as handle:
            remotes.add_remote(handle, b"upstream", backend.encode(), targets[backend])
    with repo(local) as handle:
        import_tracking(handle, side_stream, b"upstream", b"review", None)
    o.env.update(DML_TEST_CLI_SSH_REPO=str(destination), DML_TEST_CLI_SSH_LOG=str(work / "ssh.jsonl"))
    metadata = destination / ("state.json" if backend == "testrepo" else "objects/metadata.json")
    options = ["--runtime-option", f"map_size={DEFAULT_MAP_SIZE}"] if backend == "testnative" else []

    def setup(command, path=producer):
        child = subprocess.run([*o.command, *options, "-R", str(path), "--json", *map(str, command)],
                               env=o.env, capture_output=True, timeout=45)
        if child.returncode:
            raise RuntimeError(f"setup {backend}: {child.stderr.decode()}")
        return json.loads(child.stdout)

    counter = 0
    def publish(ref="review", root="base", expected="absent"):
        nonlocal counter
        counter += 1
        state = work / f"push-{counter}"
        setup(["push", "upstream", ref, "--source-id", ids[root].hex(), "--expected", expected,
               "--operation-id", f"publish-{counter}", "--state", state])
        return state

    def snapshot():
        if native:
            rows = {bytes.fromhex(key.decode()).decode(): value.decode()
                    for line in o.inventory([destination])[0].splitlines() for key, value in [line.split()]}
            files = destination / ".dml-incremental-sync-v1"
        else:
            packed = json.loads(metadata.read_bytes()) if metadata.exists() else {}
            rows = {kind + "/" + name: encoded(value).hex()
                    for kind in ("heads", "receipts") for name, value in packed.get(kind, {}).items()}
            rows.update({key: encoded(value).hex() for key, value in packed.items() if key not in ("heads", "receipts")})
            files = destination / "objects"
        immutable = {str(path.relative_to(files)): hashlib.sha256(path.read_bytes()).hexdigest()
                     for path in files.rglob("*") if path.is_file() and path != metadata}
        return rows, immutable

    def observe(label, command, fault=None, globals=()):
        before, files_before = snapshot()
        local_before = o.inventory([local])
        if backend == "ssh" and fault:
            o.env["DML_TEST_CLI_SSH_FAULT"] = fault
        extra = list(globals)
        if fault and backend != "ssh":
            extra += ["--runtime-option", "fault=" + json.dumps(fault)]
        row = o.observe(backend + "-" + label, command, local, globals=(*options, *extra))
        o.env.pop("DML_TEST_CLI_SSH_FAULT", None)
        after, files_after = snapshot()
        attempts.append({"label": row["label"], "backend": backend, "scenario": label,
                         "code": row["code"], "status": row["status"], "canonical": row["canonical"],
                         "output": [bytes.fromhex(item).decode().replace('"', '') for item in row["output"]],
                         "localUnchanged": local_before == o.inventory([local]),
                         "removed": sorted(before.keys() - after.keys()), "added": sorted(after.keys() - before.keys()),
                         "modified": sorted(key for key in before.keys() & after.keys() if before[key] != after[key]),
                         "filesChanged": sorted(key for key in files_before.keys() | files_after.keys()
                                                if files_before.get(key) != files_after.get(key))})

    original = publish()
    publish("other", "side")
    delete = ["ref", "delete", "--remote", "upstream", "review", "--expected", ids["base"].hex()]
    observe("missing", ["ref", "delete", "--remote", "upstream", "missing", "--expected", ids["base"].hex()])
    observe("mismatch", [*delete[:-1], ids["side"].hex()])
    observe("unguarded", delete[:-2])
    observe("absent-guard", [*delete[:-1], "absent"])
    observe("uppercase-guard", [*delete[:-1], ids["base"].hex().upper()])
    observe("short-guard", [*delete[:-1], "0" * 31])
    if backend in ("testrepo", "testnative"):
        observe("unsupported", delete, globals=("--runtime-option", "head_delete=false"))
    if backend == "ssh":
        observe("unsupported", delete, fault="unsupported")
    fetch_state = work / "fetch-state"
    observe("fetch-paused", ["fetch", "upstream", "review", "--source-id", ids["base"].hex(),
            "--expected", ids["side"].hex(), "--state", fetch_state], globals=("--piece-budget", "0" if backend == "testcas" else "1"))
    observe("delete", delete)
    observe("resume-fetch", ["resume", "--state", fetch_state])
    observe("repeat", delete)
    observe("tip-absent", ["tip", "upstream", "review"])
    # Retained historical receipts acknowledge the old push, never recreate its head.
    observe("lookup", ["lookup", "--state", original])
    observe("resume-push", ["resume", "--state", original])
    # Explicit new operations may recreate an absent name. Unknown never retries.
    if backend != "filesystem":
        publish()
        observe("unknown-before", delete, fault="crash-before-publish")
        observe("still-present", ["tip", "upstream", "review"])
        observe("reject-close", [*delete[:-1], ids["side"].hex()], fault="close-nonzero")
        observe("malformed", delete, fault="bad-publish-reply")
        observe("malformed-absent", ["tip", "upstream", "review"])
        publish()
        observe("success-close", delete, fault="close-nonzero")
        observe("close-absent", ["tip", "upstream", "review"])
        publish()
        observe("unknown-after", delete, fault="crash-after-publish")
        observe("unknown-absent", ["tip", "upstream", "review"])
    # Native raw 16-byte dangling targets can be released without graph loading.
    if native:
        damaged = work / "dangling-remote"
        damaged.mkdir()
        subprocess.run([str(o.args.scanner), "--seed-ref-inspection", str(damaged)], check=True)
        if backend == "ssh":
            o.env["DML_TEST_CLI_SSH_REPO"] = str(damaged)
        with repo(local) as handle:
            target = {**targets[backend], **({"repository": str(damaged)} if backend == "filesystem" else
                      {"directory": str(damaged)} if backend == "testnative" else {})}
            remotes.add_remote(handle, b"dangling", backend.encode(), target)
        # Observe the actual damaged endpoint, not the original healthy target.
        destination = damaged
        observe("dangling", ["ref", "delete", "--remote", "dangling", "dangling", "--expected", "0" * 32])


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
    with TemporaryDirectory(prefix="dml-head-delete-") as tmp:
        work = Path(tmp).resolve(strict=True)
        executables = work / "bin"
        executables.mkdir()
        for name in ("testrepo", "testcas", "testnative", "ssh"):
            target = "ssh" if name == "ssh" else "dml-remote-" + name
            shutil.copy2(getattr(args, name + "_exe"), executables / (target + (".exe" if os.name == "nt" else "")))
        o = Observer(work, args)
        o.env.update(PATH=str(executables) + os.pathsep + os.environ["PATH"], DML_TEST_ADAPTER_PYTHON=sys.executable,
                     DML_TEST_PYTHON=sys.executable, DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("cli_ssh_fixture.py").absolute()))
        attempts = []
        for backend in ("filesystem", "ssh", "testrepo", "testnative", "testcas"):
            fixture = "remote_adapter_native_fixture.py" if backend == "testnative" else "remote_adapter_fixture.py"
            o.env["DML_TEST_ADAPTER_FIXTURE"] = str(Path(__file__).with_name(fixture).absolute())
            workflow(o, backend, attempts)
        observations = [{"attempts": attempts}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in attempts]], observations, verdicts)
    print(f"guarded remote head deletion: {len(attempts)} subprocess observations accepted by Quint")


if __name__ == "__main__":
    main()
