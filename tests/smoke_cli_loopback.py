"""Installed dml over filesystem, real restricted OpenSSH and the S3 adapter.

Unix packaging exercises filesystem/S3; real OpenSSH remains opt-in. This is
not a portable gate or an AWS emulator claim.
Run outside the checkout with PYTHONPATH unset and daggerml installed. The S3
adapter may be installed in a different venv, selected by --s3-adapter.
"""
import argparse
from contextlib import contextmanager
from hashlib import sha256
import json
import os
from pathlib import Path
import pwd
import shlex
import shutil
import socket
import subprocess
import sys
from threading import Event, Thread
from uuid import uuid4

from daggerml import core
from daggerml._incremental_files import Manifest
import sync_smoke_helpers as full
from smoke_incremental_sync import verify
from sync_smoke_helpers import keygen, ssh_quote
from s3_loopback_support import head_concurrency, s3_adapter_environment, s3_server, wire_snapshot

# Test-only byte relay: the child is the unmodified installed dml serve. It logs
# actual payload bytes and can discard a publication reply AFTER reading it.
# No imported library methods or installed endpoint behavior are patched.
SSH_RELAY = r'''import json,os,subprocess,sys
from pathlib import Path
command,peer,marker,log,*flags=sys.argv[1:]
child=subprocess.Popen([command,"--map-size",str(2<<30),"serve",peer,*flags],stdin=subprocess.PIPE,stdout=subprocess.PIPE)
def copy(source,dest,length):
 remaining=length
 while remaining:
  data=source.read(min(65536,remaining))
  if not data: raise EOFError("relay truncated body")
  dest.write(data);remaining-=len(data)
 dest.flush()
try:
 while True:
  line=sys.stdin.buffer.readline((1<<20)+2)
  if not line: break
  request=json.loads(line)
  child.stdin.write(line);child.stdin.flush()
  if request["op"]=="put": copy(sys.stdin.buffer,child.stdin,request["size"])
  reply=child.stdout.readline((1<<20)+2)
  if not reply: break
  value=json.loads(reply)
  if request["op"] in ("publish","publish_batch","gc_collect","staging_cleanup") and "ok" in value and Path(marker).exists() and Path(marker).read_text()!="close":
   Path(marker).unlink();break
  if request["op"]=="close" and "ok" in value and Path(marker).exists():
   Path(marker).unlink();break
  sys.stdout.buffer.write(reply);sys.stdout.buffer.flush()
  if request["op"]=="get" and "ok" in value:
   copy(child.stdout,sys.stdout.buffer,value["ok"]["size"])
  if request["op"] in ("put","get") and "ok" in value:
   with open(log,"a") as out:
    out.write(json.dumps({"op":request["op"],"kind":request["kind"],"digest":request["digest"],
      "bytes":request["size"] if request["op"]=="put" else value["ok"]["size"]})+"\n")
  if request["op"]=="close" or value.get("terminal"): break
finally:
 child.stdin.close()
 try: status=child.wait(timeout=3)
 except subprocess.TimeoutExpired: child.kill();status=child.wait()
raise SystemExit(status if status>=0 else 1)
'''


@contextmanager
def ssh_server(work, peer, dml, sshd, *, serve_flags=()):
    host, member, stranger = (work / name for name in ("host-key", "member-key", "stranger-key"))
    host_pub, member_pub = keygen(host), keygen(member)
    keygen(stranger)
    relay, marker, wire = work / "ssh-relay.py", work / "drop-reply", work / "ssh-wire.jsonl"
    relay.write_text(SSH_RELAY)
    forced = shlex.join((sys.executable, "-IB", str(relay), str(dml), str(peer), str(marker), str(wire), *serve_flags))
    authorized = work / "authorized_keys"
    authorized.write_text(f"restrict,command={ssh_quote(forced)} {member_pub}\n")
    server_config = work / "sshd_config"
    server_config.write_text(
        f"HostKey {ssh_quote(host)}\nAuthorizedKeysFile {ssh_quote(authorized)}\n"
        f"AllowUsers {pwd.getpwuid(os.getuid()).pw_name}\nStrictModes no\nUsePAM no\n"
        "AuthenticationMethods publickey\nPubkeyAuthentication yes\nPasswordAuthentication no\n"
        "KbdInteractiveAuthentication no\nDisableForwarding yes\nPermitTunnel no\nPermitTTY no\n"
        "PermitUserRC no\nPermitUserEnvironment no\n")
    subprocess.run([sshd, "-t", "-f", server_config], check=True)
    with socket.socket() as listener, (work / "sshd.log").open("wb") as log:
        listener.bind(("127.0.0.1", 0))
        listener.listen(32)
        listener.settimeout(0.2)
        port = listener.getsockname()[1]
        known = work / "known_hosts"
        known.write_text(f"[127.0.0.1]:{port} {host_pub}\n")
        config = work / "ssh_config"
        config.write_text(f"Host dml-cli-loopback\n HostName 127.0.0.1\n Port {port}\n"
                          f" User {pwd.getpwuid(os.getuid()).pw_name}\n IdentityFile {ssh_quote(member)}\n"
                          f" UserKnownHostsFile {ssh_quote(known)}\n IdentitiesOnly yes\n IdentityAgent none\n"
                          " GlobalKnownHostsFile none\n BatchMode yes\n StrictHostKeyChecking yes\n ConnectTimeout 5\n")
        done, children = Event(), []
        def accept():
            while not done.is_set():
                try:
                    connection, _ = listener.accept()
                except socket.timeout:
                    continue
                with connection:
                    children.append(subprocess.Popen([sshd, "-i", "-e", "-f", server_config],
                                                      stdin=connection, stdout=connection, stderr=log))
        worker = Thread(target=accept, daemon=True)
        worker.start()
        try:
            yield config, marker, wire, stranger
        finally:
            done.set()
            worker.join()
            for child in children:
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()


class Client:
    def __init__(self, work, dml, env=None, config=None, server=None, ssh_wire=None):
        self.work, self.dml, self.config, self.server, self.ssh_wire = work, dml, config, server, ssh_wire
        self.env = {**os.environ, **(env or {})}
        self.env.pop("PYTHONPATH", None)
        self.rows = []

    def wire(self):
        if self.server:
            return wire_snapshot(self.server)
        return [json.loads(line) for line in self.ssh_wire.read_text().splitlines()] if self.ssh_wire and self.ssh_wire.exists() else []

    def run(self, label, repo, *args, options=(), status=None):
        before = len(self.wire())
        argv = [str(self.dml), "--map-size", str(full.MAP), "--json", "-R", str(repo)]
        if self.config:
            argv += ["--ssh-config", str(self.config), "--timeout", "60"]
        argv += list(map(str, options)) + list(map(str, args))
        child = subprocess.run(argv, env=self.env, cwd=self.work, capture_output=True, text=True, timeout=180)
        wire = self.wire()[before:]
        sent = sum(row["request_body_bytes"] for row in wire if "/pieces/" in row.get("key", "")) if self.server else sum(row["bytes"] for row in wire if row["kind"] == "pieces" and row["op"] == "put")
        received = sum(row["response_body_bytes"] for row in wire if "/pieces/" in row.get("key", "")) if self.server else sum(row["bytes"] for row in wire if row["kind"] == "pieces" and row["op"] == "get")
        row = {"label": label, "code": child.returncode, "stdout": child.stdout.strip(), "stderr": child.stderr.strip(),
               "piece_body_sent": sent, "piece_body_received": received, "wire": wire,
               "pack_body_sent": sum(row["request_body_bytes"] for row in wire if row.get("method") == "PUT" and "/packs/" in row.get("key", "")),
               "pack_body_received": sum(row["response_body_bytes"] for row in wire if row.get("method") == "GET" and "/packs/" in row.get("key", "") and row.get("range") is None),
               "index_tail_received": sum(row["response_body_bytes"] for row in wire if row.get("method") == "GET" and "/packs/" in row.get("key", "") and row.get("range") is not None)}
        self.rows.append(row)
        print(json.dumps(row), flush=True)
        if status:
            assert child.returncode == 1 and not child.stdout and status in child.stderr, row
        else:
            assert child.returncode == 0 and not child.stderr, row
            row["result"] = json.loads(child.stdout)
        assert "Connection pool is full" not in child.stderr, row
        if self.server:
            assert not self.server.failures, self.server.failures
        return row


def saved_manifest(state):
    intent = json.loads((state / "intent.json").read_bytes())
    return intent, Manifest(state / "data" / "manifests" / intent["manifest_sha256"])


def assert_id(row, root):
    assert row["result"] == {"id": root.hex()}, row


def exercise(work, args, backend, *, endpoint_url=None):
    if backend == "s3":
        return exercise_packed_s3(work, args, endpoint_url=endpoint_url)
    work.mkdir()
    source, peer, local = (work / name for name in ("source", "peer", "local"))
    # Repositories are initialized by the installed console script, not the seed helper.
    admin = Client(work, args.dml)
    for name, path in (("source", source), ("peer", peer), ("local", local)):
        admin.run("init-" + name, work / "missing", "init", path)
    selected, commits = full.history(source, 64 << 10)
    expected = {key: (value, 64 << 10) for key, value in commits.items()}
    local_head = full.seed(local, "main", 100, 1024)
    @contextmanager
    def transport():
        with ssh_server(work, peer, args.dml, args.sshd) as (config, marker, wire, stranger):
            yield Client(work, args.dml, config=config, ssh_wire=wire), {"host": "dml-cli-loopback"}, marker, stranger

    with transport() as (client, target, drop, stranger):
        def call(label, repo, *argv, options=(), status=None):
            return client.run(label, repo, *argv, options=options, status=status)
        def prepare(label, root, state, ref="review", expected="absent", operation=None):
            return call(label + "-prepare", source, "prepare", "upstream", ref, "--source-id", root.hex(),
                        "--expected", expected, "--operation-id", operation or label, "--state", state)
        def push(label, root, ref="review", expected="absent", options=(), status=None):
            state = work / (label + "-state")
            prepare(label, root, state, ref, expected)
            return call(label, source, "push", "--state", state, options=options, status=status), state
        for name, repository in (("source", source), ("local", local)):
            added = call("remote-add-" + name, repository, "remote", "add", "upstream", "--backend", backend,
                         "--target-json", json.dumps(target))
            assert added["result"] == {"name": "upstream", "backend": backend, "target": target}
            assert call("remote-list-" + name, repository, "remote", "list")["result"] == [added["result"]]
            shown = call("remote-show-" + name, repository, "remote", "show", "upstream")["result"]
            assert shown == {**added["result"], "tracking": []}
        state, fetched = work / "push-state", work / "fetch-state"
        prepared = prepare("initial", selected, state)
        assert_id(prepared, selected)
        assert prepared["wire"] == []
        _, first = saved_manifest(state)
        assert first.count == 45
        # DMLL v1 has a 24-byte fixed header plus each 16-byte selected root;
        # only record frames travel as immutable pieces. Keep the wire audit
        # exact and cross-check the canonical manifest's aggregate separately.
        piece_bytes = sum(size for _, size in first.rows())
        assert first.total == 24 + 16 * len(first.roots) + piece_bytes
        paused = call("push-paused", source, "push", "--state", state, options=("--piece-budget", "3"), status="paused")
        assert full.head(peer, "review") is None
        source.rename(work / "retired-source")
        source = work / "retired-source"
        resumed = call("push-resumed", work / "missing", "resume", "--state", state)
        assert_id(resumed, selected)
        if not endpoint_url:
            assert paused["piece_body_sent"] + resumed["piece_body_sent"] == piece_bytes
            assert paused["piece_body_received"] + resumed["piece_body_received"] == 0
        assert_id(call("tip", local, "tip", "upstream", "review"), selected)
        assert call("ls-remote", local, "ls-remote", "upstream")["result"] == [{"name": "review", "id": selected.hex()}]
        if backend == "ssh":
            verify(peer, selected, expected)
        fetch_paused = call("fetch-paused", local, "fetch", "upstream", "review", "--source-id", selected.hex(),
                            "--expected", "absent", "--state", fetched, options=("--piece-budget", "3"), status="paused")
        assert full.head(local, "review", "upstream") is None and full.head(local) == local_head.hex()
        fetch_resumed = call("fetch-resumed", local, "resume", "--state", fetched)
        assert_id(fetch_resumed, selected)
        if not endpoint_url:
            assert fetch_paused["piece_body_received"] + fetch_resumed["piece_body_received"] == piece_bytes
        verify(local, selected, expected)
        assert call("inspect-tracking", local, "inspect", "tracking", "upstream", "review")["result"]["id"] == selected.hex()
        # Endpoint is unavailable while apply runs. There must be no wire traffic.
        before = len(client.wire())
        original_env = client.env
        client.env = {**client.env, "PATH": "/nonexistent"}
        if backend == "ssh":
            offline = work / "peer-offline"
            peer.rename(offline)
        try:
            result = call("offline-apply", local, "apply", "upstream", "review", "--inspected", selected.hex(), "reviewed", "--expected", "absent")
            assert result["result"] == {"head": "reviewed", "id": selected.hex()}
        finally:
            client.env = original_env
            if backend == "ssh":
                offline.rename(peer)
        assert len(client.wire()) == before
        changed = full.seed(source, "changed", 10, 1024, selected)
        next_root = full.extend_same_tree(source, changed)
        expected_next = {**expected, changed.hex(): (10, 1024), next_root.hex(): (10, 1024)}
        next_state = work / "changed-state"
        prepare("changed", next_root, next_state, expected=selected.hex())
        _, second = saved_manifest(next_state)
        old_hashes = {digest for digest, _ in first.rows()}
        assert sum(size for digest, size in second.rows() if digest not in old_hashes) == 1452
        if backend == "ssh":
            shutil.rmtree(peer / ".dml-incremental-sync-v1")
        changed_push = call("changed-push", source, "push", "--state", next_state)
        assert_id(changed_push, next_root)
        if not endpoint_url:
            assert changed_push["piece_body_sent"] == 1452 and changed_push["piece_body_received"] == 0, changed_push
        shutil.rmtree(fetched / "data")
        changed_fetch = call("changed-fetch", local, "fetch", "upstream", "review", "--source-id", next_root.hex(),
                             "--expected", selected.hex(), "--state", work / "changed-fetch")
        if not endpoint_url:
            assert changed_fetch["piece_body_sent"] == 0, changed_fetch
            assert changed_fetch["piece_body_received"] == 1452, changed_fetch
        verify(local, next_root, expected_next)
        assert full.head(local) == local_head.hex() and full.head(local, "reviewed") == selected.hex()
        merge_pull_checks(call, local, work, selected, next_root, local_head)
        # Historical lookup is payload-free and does not reopen source/state data.
        shutil.rmtree(state / "data")
        before_intent = (state / "intent.json").read_bytes()
        lookup = call("historical-lookup", work / "missing", "lookup", "--state", state)
        assert_id(lookup, selected)
        assert lookup["piece_body_sent"] == lookup["piece_body_received"] == 0
        assert (state / "intent.json").read_bytes() == before_intent
        batch_cli_checks(call, source, work, backend, target, next_root)
        if backend == "ssh":
            lost = work / "lost-final"
            prepare("lost-final", next_root, lost, "lost-review")
            drop.touch()
            call("lost-final-reply", source, "push", "--state", lost, status="outcome_unknown")
            shutil.rmtree(lost / "data")
            reply = call("lost-final-lookup", work / "missing", "lookup", "--state", lost)
            assert_id(reply, next_root)
            assert reply["piece_body_sent"] == reply["piece_body_received"] == 0
        if backend == "ssh":
            ssh_negatives(client, local, stranger)
        client.rows[0:0] = admin.rows
        (work / "summary.json").write_text(json.dumps(client.rows, indent=2))
    return {"backend": backend, "external_endpoint": endpoint_url, "commands": len(client.rows),
            "initial_frames": 45, "changed_frames": 6, "changed_piece_bytes": 1452}


def pack_http(row, method, *, ranged=False):
    return [request for request in row["wire"] if request["method"] == method
            and "/packs/" in request["key"] and (method != "GET" or (request["range"] is not None) == ranged)]


def packed_plan(state, records):
    intent = json.loads((state / "intent.json").read_bytes())
    assert intent["stream_sha256"] is intent["manifest_sha256"] is None and intent["pointers"] == []
    plan = json.loads((state / "data" / "plan.json").read_bytes())
    assert plan["profile"] == "dml-packed-plan-v1" and plan["action"] == "push"
    pack, = plan["packs"]
    assert pack["records"] == records
    payload = (state / "data" / "packs" / pack["sha256"]).read_bytes()
    assert len(payload) == pack["size"] and sha256(payload).hexdigest() == pack["sha256"]
    return pack


def exercise_packed_s3(work, args, *, endpoint_url=None):
    """Packed CLI histories; repository DMLL/manifest assertions stay separate."""
    work.mkdir()
    source, local = work / "source", work / "local"
    admin = Client(work, args.dml)
    for name, path in (("source", source), ("local", local)):
        admin.run("init-" + name, work / "missing", "init", path)
    selected, commits = full.history(source, 64 << 10)
    expected = {key: (value, 64 << 10) for key, value in commits.items()}
    local_head = full.seed(local, "main", 100, 1024)
    target = {"bucket": "dml-full-fixture", "prefix": "cli-" + uuid4().hex if endpoint_url else "repository", "region": "us-east-1"}
    with s3_server(work) as server, s3_adapter_environment(work, server, adapter=args.s3_adapter, endpoint_url=endpoint_url) as env:
        client = Client(work, args.dml, env, server=None if endpoint_url else server)
        cache = work / "pack-cache"
        def call(label, repository, *argv, options=(), status=None):
            return client.run(label, repository, *argv, options=("--pack-cache", cache, *options), status=status)
        def prepare(label, root, state, ref="review", expected="absent", operation=None):
            row = call(label + "-prepare", source, "prepare", "upstream", ref, "--source-id", root.hex(),
                       "--expected", expected, "--operation-id", operation or label, "--state", state)
            assert row["wire"] == [], row  # Mode negotiation has no metadata/payload HTTP.
            assert not (state / "data" / "plan.json").exists()
            return row
        def push(label, root, ref="review", expected="absent", options=(), status=None):
            state = work / (label + "-state")
            prepare(label, root, state, ref, expected)
            return call(label, source, "push", "--state", state, options=options, status=status), state
        for name, repository in (("source", source), ("local", local)):
            added = call("remote-add-" + name, repository, "remote", "add", "upstream", "--backend", "s3", "--target-json", json.dumps(target))
            assert added["result"] == {"name": "upstream", "backend": "s3", "target": target}
            assert call("remote-list-" + name, repository, "remote", "list")["result"] == [added["result"]]
        state, fetched = work / "push-state", work / "fetch-state"
        assert_id(prepare("initial", selected, state), selected)
        paused = call("push-paused", source, "push", "--state", state, options=("--piece-budget", "0"), status="paused")
        first = packed_plan(state, 45)
        assert not [row for row in paused["wire"] if row["method"] == "PUT"]
        source.rename(work / "retired-source")
        source = work / "retired-source"
        resumed = call("push-resumed", work / "missing", "resume", "--state", state)
        assert_id(resumed, selected)
        if client.server:
            assert resumed["pack_body_sent"] == first["size"] and resumed["pack_body_received"] == 0
            puts, heads = pack_http(resumed, "PUT"), pack_http(resumed, "HEAD")
            assert len(puts) == len(heads) == 1 and resumed["wire"].index(heads[0]) < resumed["wire"].index(puts[0])
            assert sum(row["method"] == "PUT" and row["key"].endswith("/metadata.json") for row in resumed["wire"]) == 1
        assert_id(call("tip", local, "tip", "upstream", "review"), selected)
        assert call("ls-remote", local, "ls-remote", "upstream")["result"] == [{"name": "review", "id": selected.hex()}]
        fetch_paused = call("fetch-paused", local, "fetch", "upstream", "review", "--source-id", selected.hex(),
                            "--expected", "absent", "--state", fetched, options=("--piece-budget", "0"), status="paused")
        assert full.head(local, "review", "upstream") is None and full.head(local) == local_head.hex()
        fetch_resumed = call("fetch-resumed", local, "resume", "--state", fetched)
        assert_id(fetch_resumed, selected)
        if client.server:
            received = pack_http(fetch_paused, "GET") + pack_http(fetch_resumed, "GET")
            assert [(row["key"].rsplit("/", 1)[1], row["response_body_bytes"]) for row in received] == [(first["sha256"], first["size"])], received
        verify(local, selected, expected)
        assert call("inspect-tracking", local, "inspect", "tracking", "upstream", "review")["result"]["id"] == selected.hex()
        before, original_env = len(client.wire()), client.env
        client.env = {**client.env, "PATH": "/nonexistent"}
        try:
            result = call("offline-apply", local, "apply", "upstream", "review", "--inspected", selected.hex(), "reviewed", "--expected", "absent")
            assert result["result"] == {"head": "reviewed", "id": selected.hex()}
        finally:
            client.env = original_env
        assert len(client.wire()) == before
        changed = full.seed(source, "changed", 10, 1024, selected)
        root = full.extend_same_tree(source, changed)
        expected_next = {**expected, changed.hex(): (10, 1024), root.hex(): (10, 1024)}
        changed_push, next_state = push("changed", root, expected=selected.hex())
        second = packed_plan(next_state, 6)
        assert_id(changed_push, root)
        if client.server:
            assert changed_push["pack_body_sent"] == second["size"] and changed_push["pack_body_received"] == 0
            assert len(pack_http(changed_push, "PUT")) == 1 and not pack_http(changed_push, "HEAD")
        changed_fetch = call("changed-fetch", local, "fetch", "upstream", "review", "--source-id", root.hex(),
                             "--expected", selected.hex(), "--state", work / "changed-fetch")
        if client.server:
            assert [(row["key"].rsplit("/", 1)[1], row["response_body_bytes"]) for row in pack_http(changed_fetch, "GET")] == [(second["sha256"], second["size"])], changed_fetch
        verify(local, root, expected_next)
        assert full.head(local) == local_head.hex() and full.head(local, "reviewed") == selected.hex()
        merge_pull_checks(call, local, work, selected, root, local_head)
        shutil.rmtree(state / "data")
        frozen = (state / "intent.json").read_bytes()
        lookup = call("historical-lookup", work / "missing", "lookup", "--state", state)
        assert_id(lookup, selected)
        assert (state / "intent.json").read_bytes() == frozen
        if client.server:
            assert all(row["method"] == "GET" and row["key"].endswith("/metadata.json") for row in lookup["wire"])
            s3_checks(client, call, push, prepare, work, source, local, selected, root, first, cache, expected_next)
        batch_cli_checks(call, source, work, "s3", target, root)
        if client.server:
            lost = work / "lost-final"
            prepare("lost-final", root, lost, "lost-review")
            server.fault = "lost_ack"
            call("lost-final-reply", source, "push", "--state", lost, status="outcome_unknown")
            shutil.rmtree(lost / "data")
            recovered = call("lost-final-lookup", work / "missing", "lookup", "--state", lost)
            assert_id(recovered, root)
            assert not pack_http(recovered, "GET") and not pack_http(recovered, "PUT")
        client.rows[0:0] = admin.rows
        (work / "summary.json").write_text(json.dumps(client.rows, indent=2))
    return {"backend": "s3", "external_endpoint": endpoint_url, "commands": len(client.rows),
            "initial_records": 45, "changed_records": 6, "initial_pack_bytes": first["size"], "changed_pack_bytes": second["size"]}


def exercise_filesystem(work, args):
    """Installed repository-mode CLI, including every batch execution operand."""
    work.mkdir()
    client = Client(work, args.dml)
    source, peer, local = (work / name for name in ("source", "peer", "consumer"))
    for name, repository in (("source", source), ("peer", peer), ("consumer", local)):
        client.run("init-" + name, work / "missing", "init", repository)
    root, _ = full.history(source, 1024)
    target = {"repository": str(peer)}
    call = client.run
    for name, repository in (("source", source), ("consumer", local)):
        call("remote-" + name, repository, "remote", "add", "upstream", "--backend", "filesystem",
             "--target-json", json.dumps(target))
    state = work / "scalar-push"
    call("scalar-prepare", source, "prepare", "upstream", "review", "--source-id", root.hex(),
         "--expected", "absent", "--operation-id", "scalar", "--state", state)
    call("scalar-push-paused", source, "push", "--state", state, options=("--piece-budget", "1"), status="paused")
    assert_id(call("scalar-push-new-process-resume", work / "missing", "resume", "--state", state), root)
    fetch = work / "scalar-fetch"
    call("scalar-fetch-paused", local, "fetch", "upstream", "review", "--source-id", root.hex(),
         "--expected", "absent", "--state", fetch, options=("--piece-budget", "1"), status="paused")
    assert_id(call("scalar-fetch-new-process-resume", local, "resume", "--state", fetch), root)
    call("pull-destination", local, "ref", "create", "pulling", root.hex())
    result = call("pull", local, "pull", "upstream", "review", "--into", "pulling",
                  "--expected", root.hex(), "--state", work / "pull")["result"]
    assert result["outcome"] == "noop" and result["new"] == root.hex(), result
    batch_cli_checks(call, source, work, "filesystem", target, root)
    (work / "summary.json").write_text(json.dumps(client.rows, indent=2))
    return {"backend": "filesystem", "commands": len(client.rows)}


def batch_cli_checks(call, source, work, backend, target, old):
    root = full.seed(source, "batch-source", 15, 1024, old)
    names = ("batch-a", "batch-b")
    def update(kind, expected, selected):
        return [json.dumps({"kind": "head", "name": name, "op": kind,
                            "expected": expected, "target": selected}) for name in names]
    def push(label, descriptors, *, options=(), status=None):
        operands = [word for value in descriptors for word in ("--update", value)]
        return call(label, source, "push-batch", "upstream", *operands,
                    "--operation-id", label, "--state", work / label, options=options, status=status)
    budget = "0" if backend == "s3" else "1"
    push("batch-push-paused", update("put", None, root.hex()), options=("--piece-budget", budget), status="paused")
    result = call("batch-push-new-process-resume", work / "missing", "resume", "--state", work / "batch-push-paused")["result"]
    assert result == {"heads": dict.fromkeys(names, root.hex()), "tags": {}}, result
    consumer = work / "batch-consumer"
    call("batch-consumer-init", work / "missing", "init", consumer)
    call("batch-consumer-remote", consumer, "remote", "add", "upstream", "--backend", backend,
         "--target-json", json.dumps(target))
    fetched = work / "batch-fetch-state"
    call("batch-fetch-paused", consumer, "fetch", "upstream", "--all", "--state", fetched,
         options=("--piece-budget", budget), status="paused")
    result = call("batch-fetch-new-process-resume", consumer, "resume", "--state", fetched)["result"]
    assert all(result["heads"][name] == root.hex() for name in names), result
    result = push("batch-force", update("force_put", root.hex(), old.hex()))["result"]
    assert result == {"heads": dict.fromkeys(names, old.hex()), "tags": {}}, result
    result = push("batch-delete-only", update("delete", old.hex(), None))["result"]
    assert result == {"heads": {}, "tags": {}}, result
    assert all(full.head(consumer, name, "upstream") == root.hex() for name in names)
    state = work / "single-force-state"
    call("single-force-prepare", source, "prepare", "upstream", "review", "--source-id", old.hex(),
         "--expected", old.hex(), "--force", "--operation-id", "single-force", "--state", state)
    assert_id(call("single-force-push", source, "push", "--state", state), old)


def merge_pull_checks(call, local, work, old, root, unrelated):
    call("pull-head-create", local, "ref", "create", "pulling", old.hex())
    result = call("pull-default-ff", local, "pull", "upstream", "review", "--into", "pulling",
                  "--expected", old.hex(), "--state", work / "pull-ff")["result"]
    assert result == {"head": "pulling", "outcome": "fast_forward", "old": old.hex(),
                      "new": root.hex(), "parents": [full_parent(local, root).hex()]}, result
    assert full.head(local, "pulling") == root.hex()
    merged = call("merge-tracking-offline", local, "merge", "reviewed", "--tracking", "upstream", "review",
                  "--expected", old.hex())
    assert merged["result"] == {**result, "head": "reviewed"} and not merged["wire"], merged
    noop = call("merge-noop-offline", local, "merge", "pulling", "--commit", root.hex(), "--expected", root.hex())
    assert noop["result"] == {**result, "old": root.hex(), "outcome": "noop"} and not noop["wire"], noop
    for label, flags in (("pull-default-diverged", ()), ("pull-strict-diverged", ("--strict",))):
        call(label, local, "pull", "upstream", "review", "--into", "main", *flags,
             "--state", work / label, status="invalid_state")
        assert full.head(local) == unrelated.hex() and full.head(local, "review", "upstream") == root.hex()
    call("pull-stale-destination", local, "pull", "upstream", "review", "--into", "pulling",
         "--expected", old.hex(), "--state", work / "pull-stale", status="invalid_state")
    assert full.head(local, "pulling") == root.hex() and full.head(local, "review", "upstream") == root.hex()
    result = call("pull-explicit-merge", local, "pull", "upstream", "review", "--into", "main", "--merge",
                  "--expected", unrelated.hex(), "--state", work / "pull-merge")["result"]
    assert result["head"] == "main" and result["outcome"] == "merged" and result["old"] == unrelated.hex()
    assert result["parents"] == [unrelated.hex(), root.hex()] and full.head(local) == result["new"]
    with full.txn(local) as txn:
        view, _, count = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, bytes.fromhex(result["new"])))
        assert count == 2 and [core.object_view_parent(view, i).hex() for i in range(count)] == result["parents"]


def full_parent(local, root):
    with full.txn(local) as txn:
        view, _, count = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, root))
        assert count == 1
        return core.object_view_parent(view, 0)


def s3_checks(client, call, push, prepare, work, source, local, old, root, first, cache, expected):
    from daggerml.remote_adapter import AdapterSession, SubprocessBlobStore
    from smoke_porcelain_backends import environment
    server = client.server
    metadata = server.objects / "repository" / "metadata.json"
    cold_state = work / "cold-state"
    prepare("cold", root, cold_state, expected=root.hex())
    cold = client.run("same-tip-cold", source, "push", "--state", cold_state)
    assert len(pack_http(cold, "GET", ranged=True)) == 2 and not pack_http(cold, "GET"), cold
    warm, _ = push("same-tip-warm", root, expected=root.hex())
    assert not pack_http(warm, "GET", ranged=True) and not pack_http(warm, "GET") and not pack_http(warm, "HEAD"), warm
    assert warm["pack_body_sent"] == cold["pack_body_sent"] == 0
    # Warm publication deliberately has no HEAD preflight. Exercise the existing
    # transport's parallel head_batch separately, including repeated legal keys.
    target = {"bucket": "dml-full-fixture", "prefix": "repository", "region": "us-east-1"}
    for workers in (8, 16, 32, 1):
        result, state = push(f"workers-{workers}", root, expected=root.hex(), options=("--runtime-option", f"head_workers={workers}"))
        assert not pack_http(result, "HEAD") and "head_workers" not in (state / "intent.json").read_text()
        with environment(client.env), head_concurrency(server, workers):
            with AdapterSession("s3", target, {"head_workers": workers}, timeout=60) as session:
                heads = SubprocessBlobStore(session).head_batch(["packs/" + first["sha256"]] * workers)
                assert all(row == {"size": first["size"], "sha256": first["sha256"]} for row in heads), heads
        assert server.head_peak == workers
        with full.txn(source) as txn:
            backend, stored = core.txn_remote_get(txn, b"upstream")
            assert backend == b"s3" and json.loads(stored) == target
        print(json.dumps({"label": f"head-concurrency-{workers}", "peak": server.head_peak}), flush=True)
    victim = server.objects / "repository" / "packs" / first["sha256"]
    saved = victim.read_bytes()
    for label, content in (("missing", None), ("corrupt", saved[:-1] + bytes([saved[-1] ^ 1]))):
        if content is None:
            victim.unlink()
        else:
            victim.write_bytes(content)
        catalog = json.loads(metadata.read_bytes())["packs"]
        accepted, _ = push("old-pack-hot-" + label, root, expected=root.hex())
        assert not pack_http(accepted, "HEAD") and not pack_http(accepted, "GET") and not pack_http(accepted, "PUT"), accepted
        assert json.loads(metadata.read_bytes())["packs"] == catalog
        complete = call("complete-local-" + label, local, "fetch", "upstream", "review", "--source-id", root.hex(),
                        "--expected", root.hex(), "--state", work / ("complete-local-" + label))
        assert_id(complete, root)
        assert not pack_http(complete, "GET"), complete
        # A genuinely empty receiver must read the damaged pack and fail before
        # opening its integration writer; already-local closures above skip it.
        receiver = work / ("damaged-receiver-" + label)
        call("damaged-init-" + label, work / "missing", "init", receiver)
        call("damaged-remote-" + label, receiver, "remote", "add", "upstream", "--backend", "s3", "--target-json", json.dumps(target))
        before = (receiver / "data.mdb").read_bytes()
        rejected = call("required-body-" + label, receiver, "fetch", "upstream", "review", "--source-id", root.hex(),
                        "--expected", "absent", "--state", work / ("required-body-" + label), status="integrity_error")
        assert (receiver / "data.mdb").read_bytes() == before
        assert not [row for row in rejected["wire"] if row["method"] == "PUT"]
        pending = work / ("cold-damage-" + label)
        prepare("cold-damage-" + label, root, pending, expected=root.hex())
        rejected = client.run("required-index-" + label, source, "push", "--state", pending,
                              options=("--pack-cache", work / ("fresh-cache-" + label)), status="integrity_error")
        assert not [row for row in rejected["wire"] if row["method"] == "PUT"]
        assert victim.read_bytes() == content if content is not None else not victim.exists()
        victim.write_bytes(saved)
        retried = call("required-body-retry-" + label, receiver, "resume", "--state", work / ("required-body-" + label))
        assert_id(retried, root)
        assert [(row["key"].rsplit("/", 1)[1], row["response_body_bytes"]) for row in pack_http(retried, "GET")] == [(first["sha256"], first["size"])], retried
        verify(receiver, root, expected)
    stale, _ = push("stale", root, expected=old.hex(), status="invalid_state")
    assert not [row for row in stale["wire"] if row["method"] == "PUT"]
    raced = work / "raced-state"
    prepare("raced", root, raced, "raced")
    server.fault = "unrelated"
    raced_result = call("unrelated-cas", source, "push", "--state", raced, status="conflict")
    current = json.loads(metadata.read_bytes())
    assert "unrelated" in current["heads"] and "raced" not in current["heads"] and "raced" not in current["receipts"]
    assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in raced_result["wire"]) == 1
    conflicted = work / "conflict-state"
    prepare("conditional-conflict", root, conflicted, "conflicted")
    frozen = metadata.read_bytes()
    server.fault = "conflict"
    rejected = call("conditional-conflict", source, "push", "--state", conflicted, status="conflict")
    assert metadata.read_bytes() == frozen
    assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in rejected["wire"]) == 1
    server.fault = "redirect"
    redirected = call("redirect", local, "tip", "upstream", "review", status="transport_error")
    assert len(redirected["wire"]) == 1 and redirected["wire"][0]["method"] == "GET"
    repack_sdk_checks(client, source, target, metadata, work)


def repack_sdk_checks(client, source, target, metadata, work):
    """Real installed SDK: losing writer, old reader, clean ACK and no deletes."""
    import daggerml as dml
    from daggerml._object_store import ObjectStoreEndpoint
    from daggerml._sync_files import encoded
    from daggerml.remote_adapter import AdapterSession, SubprocessBlobStore
    from smoke_porcelain_backends import environment
    server = client.server
    old = json.loads(metadata.read_bytes())
    physical = {path.name: path.read_bytes() for path in (metadata.parent / "packs").iterdir()}
    local_before = (source / "data.mdb").read_bytes()
    assert len(old["packs"]) >= 2, old
    server.fault = "repack-writer"
    rejected = client.run("repack-rival-writer", source, "repack", "--remote", "upstream", status="conflict")
    current = json.loads(metadata.read_bytes())
    assert current["heads"] == {**old["heads"], "repack-rival": old["heads"]["review"]}
    assert current["packs"] == old["packs"] and current["receipts"] == old["receipts"]
    assert len(pack_http(rejected, "PUT")) == 1 and not pack_http(rejected, "HEAD"), rejected
    assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in rejected["wire"]) == 1
    # A framed CAS false is not a definite conflict if final process close fails.
    marker = work / "repack-close-failure"
    marker.write_text("close")
    client.env["DML_S3_LOOPBACK_CLOSE_MARKER"] = str(marker)
    server.fault = "conflict"
    try:
        uncertain = client.run("repack-conflict-unclean-close", source, "repack", "--remote", "upstream", status="outcome_unknown")
    finally:
        client.env.pop("DML_S3_LOOPBACK_CLOSE_MARKER", None)
        marker.unlink(missing_ok=True)
    assert json.loads(metadata.read_bytes()) == current
    assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in uncertain["wire"]) == 1
    with environment(client.env), AdapterSession("s3", target, timeout=60) as session:
        receiver = ObjectStoreEndpoint(SubprocessBlobStore(session), {"backend": "s3", **target}, 64 << 20)
        etag, raw = receiver.store.get_metadata()
        snapshot = core.cas_snapshot_open(raw, etag.encode("ascii"), encoded(receiver.target))
        try:
            # The reader captured old metadata before the successful repack CAS.
            result = client.run("repack-online", source, "repack", "--remote", "upstream",
                                options=("--pack-cache", work / "repack-cache", "--timeout", "60",
                                         "--runtime-option", "head_workers=2"))
            info = result["result"]
            assert info == dict(kept_packs=0, replaced_packs=len(old["packs"]), new_packs=1,
                                attempted=True, published=True, unknown=False, terminal=True, closed=True), info
            assert len(pack_http(result, "PUT")) == len(pack_http(result, "HEAD")) == 1, result
            assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in result["wire"]) == 1
            updated = json.loads(metadata.read_bytes())
            assert {key: value for key, value in updated.items() if key != "packs"} == {
                key: value for key, value in current.items() if key != "packs"}
            core.cas_snapshot_validate(snapshot, True, receiver.fetch, work, 64 << 20)
        finally:
            core.cas_snapshot_close(snapshot)
    before = len(wire_snapshot(server))
    with environment(client.env), dml.open(source) as repo:
        copied = repo.remotes["upstream"].repack(timeout=60)
        assert copied == dict(kept_packs=1, replaced_packs=0, new_packs=0,
                              attempted=False, published=False, unknown=False, terminal=True, closed=True), copied
    no_op = wire_snapshot(server)[before:]
    assert not [row for row in no_op if row["method"] in ("PUT", "DELETE")], no_op
    for path, body in physical.items():
        assert (metadata.parent / "packs" / path).read_bytes() == body
    assert not [row for row in rejected["wire"] + uncertain["wire"] + result["wire"] + no_op if row["method"] == "DELETE"]
    assert (source / "data.mdb").read_bytes() == local_before
    print(json.dumps({"repack": "PASS", "old_reader": "deep validation completed after CAS",
                      "losing_writer_cas": 1, "winning_repack_cas": 1, "delete_object": 0,
                      "noop_cas": 0, "porcelain": copied}), flush=True)


def ssh_negatives(client, local, stranger):
    original = client.config
    text = original.read_text()
    unknown, unauthorized = client.work / "unknown_config", client.work / "unauthorized_config"
    empty = client.work / "empty_known_hosts"
    empty.touch()
    unknown.write_text(text.replace(str(client.work / "known_hosts"), str(empty)))
    # Avoid retaining the authorized identity as a second offered key.
    unauthorized.write_text(text.replace(str(client.work / "member-key"), str(stranger)))
    try:
        for label, config in (("unknown-host-key", unknown), ("unauthorized-client-key", unauthorized)):
            client.config = config
            client.run(label, local, "tip", "upstream", "review", status="transport_error")
    finally:
        client.config = original
    child = subprocess.run(["ssh", "-T", "-F", str(original), "--", "dml-cli-loopback", "unexpected-command"],
                           input=b"", capture_output=True, env=client.env, timeout=30)
    assert child.returncode != 0 and not child.stdout and b"invalid_argument" in child.stderr, child
    print(json.dumps({"label": "unexpected-command", "code": child.returncode, "stderr": child.stderr.decode().strip()}), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="fresh persistent evidence directory outside build/")
    parser.add_argument("--dml", type=Path, default=shutil.which("dml"))
    parser.add_argument("--s3-adapter", type=Path)
    parser.add_argument("--sshd", default=shutil.which("sshd") or "/usr/sbin/sshd")
    parser.add_argument("--backend", choices=("filesystem", "ssh", "s3", "all"), default="all")
    parser.add_argument("--s3-endpoint-url", help="optional extra loopback endpoint; precreate dml-full-fixture bucket")
    args = parser.parse_args()
    if not args.dml or not args.dml.is_file():
        parser.error("--dml must select an installed console script")
    args.dml = args.dml.absolute()
    args.work = args.work.absolute()
    args.work.mkdir()
    results = ([exercise_filesystem(args.work / "filesystem", args)] if args.backend in ("filesystem", "all") else [])
    results += [exercise(args.work / backend, args, backend) for backend in ("ssh", "s3") if args.backend in (backend, "all")]
    if args.s3_endpoint_url and args.backend in ("s3", "all"):
        results.append(exercise(args.work / "s3-external", args, "s3", endpoint_url=args.s3_endpoint_url))
    (args.work / "summary.json").write_text(json.dumps(results, indent=2))
    print(json.dumps({"installed_cli_loopback": "passed", "results": results}), flush=True)


if __name__ == "__main__":
    main()
