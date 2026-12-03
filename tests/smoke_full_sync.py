"""Installed full-sync-v1 consumer evidence; OpenSSH and SDK use loopback only."""

import argparse
from base64 import b64decode, b64encode
from contextlib import contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import pwd
import shutil
import socket
import subprocess
import sys
from threading import Event, Thread
from urllib.parse import urlsplit

from daggerml import core
from daggerml._sync_files import Files, Manifest, file_hash

MAP = 2 << 30


@contextmanager
def txn(path, write=False, create=False):
    repo = core.repo_open(path, create, MAP)
    transaction = core.txn_begin(repo, core.TXN_WRITE if write else core.TXN_READ)
    try:
        yield transaction
    finally:
        core.txn_abort(transaction)
        core.repo_close(repo)


def seed(path, ref, value, size, *parents):
    with txn(path, True, True) as transaction:
        payload = (f"payload-{value:04d}-".encode() + b"x" * size)[:size]
        datum = core.txn_put_datum(transaction, core.datum_encode(core.DATUM_STRING, payload))
        node = core.txn_put_object(transaction, core.REC_NODE, core.object_encode(core.REC_NODE, datum))
        dag = core.txn_put_object(transaction, core.REC_DAG, core.object_encode(core.REC_DAG, node))
        tree = core.txn_put_object(transaction, core.REC_TREE, core.object_encode(core.REC_TREE, b"snapshot", dag))
        commit = core.txn_put_object(transaction, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, *parents))
        core.txn_ref_create(transaction, ref.encode(), commit)
        core.txn_commit(transaction)
    return commit


def history(path, size, extra=0):
    a = seed(path, "a", 1, size)
    b = seed(path, "b", 2, size, a)
    c = seed(path, "c", 3, size, b)
    d = seed(path, "d", 4, size, c)
    e = seed(path, "e", 5, size, a)
    f = seed(path, "f", 6, size, e)
    g = seed(path, "g", 7, size, f)
    h = seed(path, "h", 8, size, d, g)
    i = seed(path, "main", 9, size, h)
    commits = {commit.hex(): value for value, commit in enumerate((a, b, c, d, e, f, g, h, i), 1)}
    for value in range(10, 10 + extra):
        i = seed(path, f"extra-{value}", value, size, i)
        commits[i.hex()] = value
    if extra:
        point(path, "main", i)
    return i, commits


def head(path, ref="main", remote=None):
    with txn(path) as transaction:
        try:
            return (core.txn_ref_get(transaction, ref.encode()) if remote is None else
                    core.txn_tracking_ref_get(transaction, remote.encode(), ref.encode())).hex()
        except core.Error as error:
            if error.args[0] == "not_found":
                return None
            raise


def point(path, ref, commit):
    with txn(path, True) as transaction:
        core.txn_ref_update(transaction, ref.encode(), commit)
        core.txn_commit(transaction)


def extend_same_tree(path, selected):
    """A new stream with every old frame shared, plus one new commit."""
    with txn(path, True) as transaction:
        _, tree, _ = core.object_decode(core.txn_get_object(transaction, core.REC_COMMIT, selected))
        commit = core.txn_put_object(transaction, core.REC_COMMIT,
                                    core.object_encode(core.REC_COMMIT, tree, selected))
        core.txn_ref_create(transaction, b"next", commit)
        core.txn_commit(transaction)
    return commit


def collect(path):
    with txn(path, True) as transaction:
        removed = core.txn_collect_garbage(transaction)
        core.txn_commit(transaction)
        return removed


def closure(path, selected, expected, size):
    pending, seen = [selected], set()
    with txn(path) as transaction:
        while pending:
            commit = pending.pop()
            if commit.hex() in seen:
                continue
            seen.add(commit.hex())
            view, tree, count = core.object_decode(core.txn_get_object(transaction, core.REC_COMMIT, commit))
            pending.extend(core.object_view_parent(view, index) for index in range(count))
            tree_view, _, _ = core.object_decode(core.txn_get_object(transaction, core.REC_TREE, tree))
            dag, _ = core.object_view_entry(tree_view, 0)
            _, node, _ = core.object_decode(core.txn_get_object(transaction, core.REC_DAG, dag))
            _, datum, _ = core.object_decode(core.txn_get_object(transaction, core.REC_NODE, node))
            payload, kind = core.datum_decode(core.txn_get_datum(transaction, datum))
            prefix = f"payload-{expected[commit.hex()]:04d}-".encode()
            digest = hashlib.sha256(prefix[:size])
            remaining = max(0, size - len(prefix))
            while remaining:
                count = min(64 << 10, remaining)
                digest.update(b"x" * count)
                remaining -= count
            if (kind != core.DATUM_STRING or len(payload) != size
                    or hashlib.sha256(payload).digest() != digest.digest()):
                raise RuntimeError("exact transferred payload length/hash mismatch")
    return seen


def identity(path):
    return file_hash(Path(path) / "data.mdb", MAP)[0]


def staged(path):
    directory = Path(path)
    return {p.name: (p.stat().st_ino, p.stat().st_mtime_ns, p.stat().st_size)
            for p in directory.glob("*") if p.is_file() and not p.name.startswith(".")}


DRIVER = '''import os,sys,json,resource,tracemalloc
from pathlib import Path
tracemalloc.start()
if os.environ.get("DML_FULL_SDK_URL"):
 import boto3
 from botocore.config import Config
 from botocore.httpsession import URLLib3Session
 from urllib.parse import urlsplit
 client,send=boto3.client,URLLib3Session.send
 endpoint=os.environ["DML_FULL_SDK_URL"]
 def local_client(service,**kwargs):
  assert service=="s3"
  config=kwargs.pop("config")
  assert config.ignore_configured_endpoint_urls
  config=config.merge(Config(s3={"addressing_style":"path"},proxies={}))
  return client(service,**kwargs,config=config,endpoint_url=endpoint,
    aws_access_key_id="fixture-key",aws_secret_access_key="fixture-secret")
 def local_send(session,request):
  assert urlsplit(request.url).netloc==urlsplit(endpoint).netloc, "SDK egress forbidden"
  return send(session,request)
 boto3.client=local_client
 URLLib3Session.send=local_send
from daggerml import full_sync
if os.environ.get("DML_FULL_HIDE_CAPABILITY"):
 delattr(full_sync.core,"repo_export_commit_file")
try:
 result=full_sync.main(sys.argv[1:])
finally:
 report=os.environ.get("DML_FULL_MEMORY")
 if report:
  metrics={"rss_kib":resource.getrusage(resource.RUSAGE_SELF).ru_maxrss,
    "python_traced_peak":tracemalloc.get_traced_memory()[1]}
  status=Path("/proc/self/status")
  if status.exists():
   for line in status.read_text().splitlines():
    if line.startswith(("VmHWM:","VmRSS:","VmSize:")):
     name,value,*_=line.split();metrics[name.rstrip(":")+"_kib"]=int(value)
  Path(report).write_text(json.dumps(metrics))
raise SystemExit(result)
'''


class Client:
    def __init__(self, work, env=None, config=None):
        self.work, self.env, self.config = work, {**os.environ, **(env or {})}, config
        self.driver = work / "consumer.py"
        self.driver.write_text(DRIVER)
        self.results = []

    def run(self, label, *args, ok=True, status=None):
        report = self.work / f"memory-{len(self.results):02d}-{label}.json"
        command = [sys.executable, "-IB", self.driver, "--map-size", str(MAP)]
        if self.config:
            command.extend(("--ssh-config", str(self.config), "--timeout", "180"))
        command.extend(map(str, args))
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                   env={**self.env, "DML_FULL_MEMORY": str(report)})
        finished, samples = Event(), {"anon_peak_kib": 0, "sampled_rss_peak_kib": 0}
        def sample():
            while not finished.is_set():
                try:
                    fields = dict(line.split(":", 1) for line in Path(f"/proc/{process.pid}/status").read_text().splitlines()
                                  if ":" in line)
                    samples["anon_peak_kib"] = max(samples["anon_peak_kib"], int(fields.get("RssAnon", "0").split()[0]))
                    samples["sampled_rss_peak_kib"] = max(samples["sampled_rss_peak_kib"], int(fields.get("VmRSS", "0").split()[0]))
                except (OSError, ValueError):
                    pass
                finished.wait(0.005)
        monitor = Thread(target=sample, daemon=True)
        monitor.start()
        try:
            stdout, stderr = process.communicate(timeout=240)
        finally:
            finished.set()
            monitor.join()
            if process.poll() is None:
                process.kill()
                process.wait()
        result = subprocess.CompletedProcess(command, process.returncode, stdout, stderr)
        evidence = {"label": label, "code": result.returncode, "stdout": result.stdout.strip(),
                    "stderr": result.stderr.strip(), **json.loads(report.read_text()), **samples}
        self.results.append(evidence)
        print(json.dumps(evidence), flush=True)
        if ok:
            assert result.returncode == 0 and len(result.stdout.strip()) == 32 and not result.stderr, evidence
        else:
            assert result.returncode != 0 and not result.stdout and (status is None or status in result.stderr), evidence
        return result


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def reply(self, status, data=b"", length=None, **headers):
        self.send_response(status)
        self.send_header("Content-Length", str(len(data) if length is None else length))
        self.send_header("Connection", "close")
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)
        self.close_connection = True

    def dispatch(self):
        key = urlsplit(self.path).path.removeprefix("/dml-full-fixture/")
        assert not key.startswith("/") and ".." not in key.split("/")
        path = self.server.objects / key
        wire = {"method": self.command, "key": key, "if_match": self.headers.get("If-Match"),
                "if_none": self.headers.get("If-None-Match")}
        self.server.wire.append(wire)
        try:
            auth = self.headers.get("Authorization", "")
            assert auth.startswith("AWS4-HMAC-SHA256 ") and "/us-east-1/s3/" in auth
            if self.command in ("GET", "HEAD"):
                if not path.exists():
                    self.reply(404, b"<Error><Code>NoSuchKey</Code></Error>")
                    return
                digest, size = file_hash(path, 2 << 30)
                headers = {"ETag": '"' + digest + '"'}
                if self.command == "HEAD":
                    headers.update(x_amz_checksum_sha256=b64encode(bytes.fromhex(digest)).decode(),
                                   x_amz_checksum_type="FULL_OBJECT")
                self.reply(200, length=size, **headers)
                if self.command == "GET":
                    with path.open("rb") as stream:
                        shutil.copyfileobj(stream, self.wfile, 64 << 10)
                return
            assert self.command == "PUT"
            checksum = self.headers.get("x-amz-checksum-sha256")
            assert checksum and bool(self.headers.get("If-Match")) != bool(self.headers.get("If-None-Match"))
            signed = auth.partition("SignedHeaders=")[2].partition(",")[0].split(";")
            assert "x-amz-checksum-sha256" in signed
            assert ("if-match" if self.headers.get("If-Match") else "if-none-match") in signed
            size = int(self.headers["Content-Length"])
            path.parent.mkdir(parents=True, exist_ok=True)
            temp = path.with_name(path.name + ".upload")
            actual = hashlib.sha256()
            with temp.open("wb") as out:
                remaining = size
                while remaining:
                    data = self.rfile.read(min(64 << 10, remaining))
                    assert data
                    actual.update(data)
                    out.write(data)
                    remaining -= len(data)
            assert actual.digest() == b64decode(checksum)
            if key.endswith("metadata.json") and self.server.fault == "unrelated":
                self.server.fault = None
                value = json.loads(path.read_bytes())
                value["heads"]["unrelated"] = value["heads"]["review"]
                path.write_bytes(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())
            if (self.headers.get("If-None-Match") == "*" and path.exists()) or (
                self.headers.get("If-Match") and (not path.exists() or
                    self.headers["If-Match"] != '"' + file_hash(path, 2 << 30)[0] + '"')):
                temp.unlink()
                self.reply(412, b"<Error><Code>PreconditionFailed</Code></Error>")
                return
            if key.endswith("metadata.json") and self.server.fault == "conflict":
                self.server.fault = None
                temp.unlink()
                self.reply(409, b"<Error><Code>ConditionalRequestConflict</Code></Error>")
                return
            temp.replace(path)
            if key.endswith("metadata.json") and self.server.fault == "lost_ack":
                self.server.fault = None
                self.close_connection = True
                self.connection.shutdown(socket.SHUT_RDWR)
                self.connection.close()
                return
            self.reply(200, ETag='"' + actual.hexdigest() + '"')
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True
        except Exception as error:
            self.server.failures.append(repr(error))
            self.reply(500, b"<Error><Code>FixtureError</Code></Error>")

    do_GET = do_HEAD = do_PUT = dispatch


@contextmanager
def s3_server(work):
    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        server.objects = work / "s3-objects"
        server.objects.mkdir()
        server.wire, server.failures, server.fault = [], [], None
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()
            (work / "s3-wire.json").write_text(json.dumps(server.wire, indent=2))
            assert not server.failures, server.failures


@contextmanager
def ssh_server(work, peer, module="full_sync"):
    from smoke_ssh_loopback import keygen, ssh_quote
    sshd = shutil.which("sshd") or "/usr/sbin/sshd"
    host, member = work / "host-key", work / "member-key"
    host_pub, member_pub = keygen(host), keygen(member)
    authorized = work / "authorized_keys"
    endpoint = " ".join((str(sys.executable), "-IB -m daggerml.full_sync serve", str(peer)))
    # All paths here are fixture-owned generated paths without whitespace.
    authorized.write_text(f"restrict,command={ssh_quote(endpoint)} {member_pub}\n")
    marker = work / "drop-reply"
    wrapper = work / "forced.py"
    wrapper.write_text('''import os,sys,json,resource
from pathlib import Path
from daggerml import full_sync
original=full_sync.LocalEndpoint.publish
caps=full_sync.LocalEndpoint.capabilities
def capabilities(self):
 result=caps(self)
 if Path(sys.argv[2]).with_name("unsupported-profile").exists():
  result["profile"]="unsupported"
 return result
full_sync.LocalEndpoint.capabilities=capabilities
def publish(self,intent):
 result=original(self,intent)
 status=Path("/proc/self/status")
 values={"rss_kib":resource.getrusage(resource.RUSAGE_SELF).ru_maxrss}
 if status.exists():
  for line in status.read_text().splitlines():
   if line.startswith(("VmHWM:","VmRSS:","RssAnon:")):
    name,value,*_=line.split();values[name.rstrip(":")+"_kib"]=int(value)
 Path(sys.argv[2]).with_name("server-memory-"+intent["operation_id"]+".json").write_text(json.dumps(values))
 marker=Path(sys.argv[2])
 if marker.exists():
  marker.unlink()
  os._exit(0)
 return result
full_sync.LocalEndpoint.publish=publish
raise SystemExit(full_sync.main(["serve",sys.argv[1]]))
'''.replace("full_sync", module))
    import shlex
    endpoint = shlex.join((sys.executable, "-IB", str(wrapper), str(peer), str(marker)))
    authorized.write_text(f"restrict,command={ssh_quote(endpoint)} {member_pub}\n")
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
        listener.listen(10)
        listener.settimeout(0.2)
        port = listener.getsockname()[1]
        known = work / "known_hosts"
        known.write_text(f"[127.0.0.1]:{port} {host_pub}\n")
        config = work / "ssh_config"
        config.write_text(f"Host dml-full-loopback\n HostName 127.0.0.1\n Port {port}\n"
                          f" User {pwd.getpwuid(os.getuid()).pw_name}\n IdentityFile {ssh_quote(member)}\n"
                          f" UserKnownHostsFile {ssh_quote(known)}\n IdentitiesOnly yes\n IdentityAgent none\n"
                          " GlobalKnownHostsFile none\n BatchMode yes\n StrictHostKeyChecking yes\n ConnectTimeout 5\n")
        done, children = [], []
        def accept():
            while not done:
                try:
                    connection, _ = listener.accept()
                except socket.timeout:
                    continue
                with connection:
                    children.append(subprocess.Popen([sshd, "-i", "-e", "-f", server_config],
                                                      stdin=connection, stdout=connection, stderr=log))
        thread = Thread(target=accept, daemon=True)
        thread.start()
        try:
            yield config, marker
        finally:
            done.append(True)
            thread.join()
            for child in children:
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()


def exercise(work, backend, size, extra=0):
    work.mkdir()
    source, peer, local = (work / name for name in ("source", "peer", "local"))
    selected, commits = history(source, size, extra)
    replacement = seed(peer, "private", 99, 1024)
    local_head = seed(local, "main", 100, 1024)
    with core_repo(source) as repo:
        try:
            core.repo_export_commit(repo, selected)
        except core.Error as error:
            if size * 9 > 64 << 20:
                assert error.args[0] == "invalid_bounds"
        else:
            assert size * 9 < 64 << 20
    @contextmanager
    def transport():
        if backend == "ssh":
            with ssh_server(work, peer) as (config, marker):
                yield Client(work, config=config), ("--backend", "ssh", "--host", "dml-full-loopback"), marker, None
        elif backend == "s3":
            with s3_server(work) as server:
                yield Client(work, {"DML_FULL_SDK_URL": f"http://127.0.0.1:{server.server_port}"}), (
                    "--backend", "s3", "--bucket", "dml-full-fixture", "--prefix", "repository", "--region", "us-east-1"), None, server
        else:
            yield Client(work), ("--backend", "filesystem", "--repository", peer), None, None
    with transport() as (client, target, drop, server):
        state = work / "push-state"
        client.run("prepare", "prepare", source, selected.hex(), state, "main", "absent", "initial", *target)
        intent = json.loads((state / "intent.json").read_bytes())
        manifest = Manifest(state / "data" / "manifests" / intent["manifest_sha256"])
        assert manifest.total > 64 << 20 if size * 9 > 64 << 20 else manifest.total > size * 9
        before = identity(peer)
        # Unsupported native/endpoint/remote metadata capability MUST be
        # refused before the first new-endpoint staging mutation.
        if backend == "filesystem":
            client.env["DML_FULL_HIDE_CAPABILITY"] = "1"
            client.run("capability-refused", "push", state, ok=False, status="unsupported_profile")
            client.env.pop("DML_FULL_HIDE_CAPABILITY")
            assert not (peer / ".dml-full-sync-v1").exists()
        elif backend == "ssh":
            unsupported = work / "unsupported-profile"
            unsupported.touch()
            client.run("capability-refused", "push", state, ok=False, status="unsupported_profile")
            unsupported.unlink()
            assert not (peer / ".dml-full-sync-v1").exists()
        else:
            metadata = server.objects / "repository" / "metadata.json"
            metadata.parent.mkdir()
            metadata.write_text('{"version":1,"heads":{},"receipts":{}}')
            client.run("capability-refused", "push", state, ok=False, status="unsupported_profile")
            assert all(call["method"] == "GET" for call in server.wire)
            assert not (server.objects / "repository" / "snapshots").exists()
            old_progress = b'{"profile":"dml-full-sync-v1","version":1,"heads":{},"receipts":{}}'
            metadata.write_bytes(old_progress)
            client.run("old-progress-refused", "push", state, ok=False, status="unsupported_profile")
            assert metadata.read_bytes() == old_progress
            assert all(call["method"] == "GET" for call in server.wire)
            assert not (server.objects / "repository" / "snapshots").exists()
            metadata.unlink()
        client.run("push-paused", "--piece-budget", "3", "push", state, ok=False, status="paused")
        assert identity(peer) == before and head(peer) is None
        if server:
            assert not (server.objects / "repository" / "metadata.json").exists()
        def scoped_directory(saved_intent):
            root = server.objects / "repository" if server else peer / ".dml-full-sync-v1"
            return root / "snapshots" / saved_intent["stream_sha256"] / "pieces"
        piece_dir = scoped_directory(intent)
        completed = staged(piece_dir)
        assert len(completed) == 3
        source.rename(work / "retired-source")
        # Source-independent explicit resume in a NEW process.
        wire_before = len(server.wire) if server else 0
        client.run("push-resumed", "resume", state)
        assert all(staged(piece_dir).get(key) == value for key, value in completed.items())
        if server:
            assert not [call for call in server.wire[wire_before:] if call["method"] in ("PUT", "GET")
                        and call["key"].split("/")[-1] in completed]
        else:
            assert closure(peer, selected, commits, size) == set(commits)
            assert collect(peer) == 0 and closure(peer, selected, commits, size) == set(commits)
        # Strict M1: a DIFFERENT captured stream cannot query or reuse the old
        # stream's completion namespace, even though all old record hashes are
        # stable. Its three-piece budget must transfer three shared frames.
        original_scope = staged(piece_dir)
        next_root = extend_same_tree(work / "retired-source", selected)
        next_state = work / "next-state"
        client.run("next-prepare", "prepare", work / "retired-source", next_root.hex(), next_state,
                   "next-review", "absent", "next-operation", *target)
        next_intent = json.loads((next_state / "intent.json").read_bytes())
        next_manifest = Manifest(next_state / "data" / "manifests" / next_intent["manifest_sha256"])
        assert next_intent["stream_sha256"] != intent["stream_sha256"]
        assert next_manifest.count == manifest.count + 1
        next_directory = scoped_directory(next_intent)
        cross_wire_start = len(server.wire) if server else 0
        client.run("next-paused", "--piece-budget", "3", "push", next_state, ok=False, status="paused")
        next_completed = staged(next_directory)
        assert len(next_completed) == 3 and set(next_completed) <= set(original_scope)
        if server:
            assert "next-review" not in json.loads((server.objects / "repository" / "metadata.json").read_bytes())["heads"]
        else:
            assert head(peer, "next-review") is None
        next_resume_start = len(server.wire) if server else 0
        client.run("next-resumed", "resume", next_state)
        full_next = staged(next_directory)
        assert len(full_next) == manifest.count + 1
        assert len(full_next.keys() & original_scope.keys()) == manifest.count
        assert all(full_next.get(key) == value for key, value in next_completed.items())
        assert staged(piece_dir) == original_scope
        if server:
            expected_prefix = f'repository/snapshots/{next_intent["stream_sha256"]}/pieces/'
            piece_calls = [call for call in server.wire[cross_wire_start:] if "/pieces/" in call["key"]]
            assert all(call["key"].startswith(expected_prefix) for call in piece_calls)
            assert len([call for call in piece_calls if call["method"] == "PUT"]) == next_manifest.count
            assert not [call for call in server.wire[next_resume_start:] if call["method"] in ("PUT", "GET")
                        and call["key"].startswith(expected_prefix) and call["key"].split("/")[-1] in next_completed]
            metadata = server.objects / "repository" / "metadata.json"
            value = json.loads(metadata.read_bytes())
            assert value["heads"].pop("next-review")["root"] == next_root.hex()
            metadata.write_text(json.dumps(value, sort_keys=True, separators=(",", ":")))
        else:
            assert head(peer, "next-review") == next_root.hex()
            with txn(peer, True) as transaction:
                core.txn_ref_delete_expected(transaction, b"next-review", next_root)
                core.txn_commit(transaction)
            assert collect(peer) == 1  # The original main still retains every old object.
        fetch = work / "fetch-state"
        client.run("fetch-paused", "--piece-budget", "3", "fetch", fetch, selected.hex(), local,
                   "upstream", "main", "absent", *target, ok=False, status="paused")
        assert head(local) == local_head.hex() and head(local, remote="upstream") is None
        received = staged(fetch / "data" / "pieces")
        assert len(received) == 3
        # The source selection is captured: moving the ORIGINAL source head
        # after pause cannot make resume silently select that different tip.
        if not server:
            point(peer, "main", replacement)
            assert collect(peer) == len(commits) * 5
        else:
            metadata = server.objects / "repository" / "metadata.json"
            value = json.loads(metadata.read_bytes())
            value["heads"].pop("main")
            metadata.write_text(json.dumps(value, sort_keys=True, separators=(",", ":")))
        # Missing source staging piece cannot publish, even when all of the
        # original live selected history has already been collected.
        missing_digest, _ = next(row for index, row in enumerate(manifest.rows()) if index == 3)
        missing = piece_dir / missing_digest
        missing_payload = missing.read_bytes()
        missing.unlink()
        client.run("missing-piece", "resume", fetch, ok=False, status="integrity_error")
        assert head(local, remote="upstream") is None
        missing.write_bytes(missing_payload)
        # Corruption/truncation is not a verified completion and cannot publish.
        corrupt = next((fetch / "data" / "pieces").glob("*"))
        saved = corrupt.read_bytes()
        corrupt.write_bytes(saved[:-1])
        client.run("corrupt-resume", "resume", fetch, ok=False, status="integrity_error")
        assert head(local, remote="upstream") is None
        corrupt.unlink()  # Explicit caller repair of this fixture-owned staging file.
        client.run("fetch-resumed", "resume", fetch)
        assert head(local) == local_head.hex() and head(local, remote="upstream") == selected.hex()
        assert closure(local, selected, commits, size) == set(commits) and collect(local) == 0
        network_before = len(server.wire) if server else None
        # Offline inspection above and explicit guarded apply use only the
        # retained destination; fetch never changed its existing local head.
        with core_repo(local) as repo:
            core.repo_apply_tracking(repo, b"upstream", b"main", selected, b"reviewed", None)
        assert head(local, "reviewed") == selected.hex() and head(local) == local_head.hex()
        if server:
            assert len(server.wire) == network_before
        for key, value in received.items():
            if key != corrupt.name:
                assert staged(fetch / "data" / "pieces").get(key) == value
        # FS/SSH selected history was collected after the original source head
        # moved. S3 has no remote GC: remove only this fixture's owned payloads
        # to demonstrate historical receipts do not consult their availability.
        if server:
            shutil.rmtree(server.objects / "repository" / "snapshots")
            shutil.rmtree(server.objects / "repository" / "manifests")
        # Historical lookup/retry must work without even the client's captured
        # payload path, not merely avoid selecting the retired source ref.
        (state / "data").rename(work / "retired-push-payload")
        local_before = identity(local)
        metadata = server.objects / "repository" / "metadata.json" if server else None
        receiver_before = metadata.read_bytes() if server else identity(peer)
        historical_wire = len(server.wire) if server else 0
        client.run("historical-lookup", "lookup", state)
        client.run("historical-retry", "push", state)
        assert identity(local) == local_before
        assert (metadata.read_bytes() if server else identity(peer)) == receiver_before
        if server:
            assert all(call["method"] == "GET" and call["key"] == "repository/metadata.json"
                       for call in server.wire[historical_wire:])
        # Exact intent tampering refuses before reaching any endpoint mutation.
        changed = dict(intent)
        changed["ref"] = "different"
        (state / "intent.json").write_text(json.dumps(changed))
        client.run("changed-intent", "resume", state, ok=False, status="invalid_state")
        (state / "intent.json").write_text(json.dumps(intent))
        # A fresh independent operation loses only its final acknowledgment.
        lost = work / "lost-state"
        client.run("lost-prepare", "prepare", work / "retired-source", selected.hex(), lost,
                   "review", "absent", "lost-operation", *target)
        if drop:
            drop.touch()
        if server:
            server.fault = "lost_ack"
        client.run("lost-push", "push", lost, ok=backend == "filesystem", status="outcome_unknown")
        client.run("lost-lookup", "lookup", lost)
        # Stale guard rejected atomically even after all external pieces exist.
        stale = work / "stale-state"
        client.run("stale-prepare", "prepare", work / "retired-source", selected.hex(), stale,
                   "private" if not server else "review", "absent", "stale-operation", *target)
        metadata = server.objects / "repository" / "metadata.json" if server else None
        frozen = metadata.read_bytes() if server else identity(peer)
        client.run("stale-rejected", "push", stale, ok=False, status="invalid_state")
        assert (metadata.read_bytes() if server else identity(peer)) == frozen
        if server:
            racing = work / "racing-state"
            client.run("race-prepare", "prepare", work / "retired-source", selected.hex(), racing,
                       "raced", "absent", "racing-operation", *target)
            old_metadata = json.loads(metadata.read_bytes())
            wire_start = len(server.wire)
            server.fault = "unrelated"
            client.run("disjoint-cas-conflict", "push", racing, ok=False, status="conflict")
            new_metadata = json.loads(metadata.read_bytes())
            assert new_metadata["heads"] == {**old_metadata["heads"], "unrelated": old_metadata["heads"]["review"]}
            assert new_metadata["receipts"] == old_metadata["receipts"]
            assert len([call for call in server.wire[wire_start:] if call["method"] == "PUT"
                        and call["key"].endswith("metadata.json")]) == 1
        (work / "summary.json").write_text(json.dumps({"backend": backend, "selected": selected.hex(),
            "commits": sorted(commits), "stream_bytes": manifest.total, "piece_count": manifest.count,
            "reused_push": len(completed), "reused_fetch": len(received) - 1,
            "cross_stream_frames": next_manifest.count, "cross_stream_shared": manifest.count,
            "cross_stream_reused": len(next_completed),
            "cross_stream_puts": next_manifest.count if server else None,
            "observations": client.results}, indent=2))


@contextmanager
def core_repo(path):
    repo = core.repo_open(path, False, MAP)
    try:
        yield repo
    finally:
        core.repo_close(repo)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path, help="fresh persistent evidence directory, outside build/")
    parser.add_argument("--backend", choices=("filesystem", "ssh", "s3", "all"), default="all")
    parser.add_argument("--record-bytes", type=int, default=8 << 20)
    parser.add_argument("--extra-commits", type=int, default=0, help="extend selected closure without increasing record size")
    args = parser.parse_args()
    args.work.mkdir()
    for backend in (("filesystem", "ssh", "s3") if args.backend == "all" else (args.backend,)):
        exercise(args.work / backend, backend, args.record_bytes, args.extra_commits)
    print("Installed full-sync consumers passed; AWS/IAM/TLS were not exercised.")


if __name__ == "__main__":
    main()
