"""Shared installed incremental/CLI loopback fixtures (not shipped in wheels)."""

from contextlib import contextmanager
import os
from pathlib import Path
import pwd
import shutil
import socket
import subprocess
import sys
from threading import Thread

from daggerml import core
from daggerml._sync_files import file_hash

MAP = 2 << 30


@contextmanager
def core_repo(path):
    repo = core.repo_open(path, False, MAP)
    try:
        yield repo
    finally:
        core.repo_close(repo)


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
    selected = seed(path, "main", 9, size, h)
    commits = {commit.hex(): value for value, commit in enumerate((a, b, c, d, e, f, g, h, selected), 1)}
    for value in range(10, 10 + extra):
        selected = seed(path, f"extra-{value}", value, size, selected)
        commits[selected.hex()] = value
    if extra:
        point(path, "main", selected)
    return selected, commits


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
    with txn(path, True) as transaction:
        _, tree, _ = core.object_decode(core.txn_get_object(transaction, core.REC_COMMIT, selected))
        commit = core.txn_put_object(transaction, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree, selected))
        core.txn_ref_create(transaction, b"next", commit)
        core.txn_commit(transaction)
    return commit


def identity(path):
    return file_hash(Path(path) / "data.mdb", MAP)[0]


def staged(path):
    return {p.name: (p.stat().st_ino, p.stat().st_mtime_ns, p.stat().st_size)
            for p in Path(path).glob("*") if p.is_file() and not p.name.startswith(".")}


def ssh_quote(value):
    text = str(value)
    if "\n" in text or "\r" in text:
        raise ValueError("OpenSSH configuration values must fit on one line")
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def keygen(path):
    subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "dml-loopback-smoke", "-f", path],
                   check=True, timeout=10)
    return path.with_suffix(".pub").read_text(encoding="ascii").strip()


@contextmanager
def ssh_server(work, peer):
    sshd = shutil.which("sshd") or "/usr/sbin/sshd"
    host, member = work / "host-key", work / "member-key"
    host_pub, member_pub = keygen(host), keygen(member)
    authorized, marker, wrapper = work / "authorized_keys", work / "drop-reply", work / "forced.py"
    # Faults wrap only the test process's native action boundary. Successful
    # reply actions establish durable completion before an ACK is discarded.
    wrapper.write_text('''import os,sys,json,resource
from pathlib import Path
from daggerml import _incremental_ssh as wire
from daggerml.cli import main
original_request=wire.core.endpoint_request
original_advance=wire.core.endpoint_advance
request={}
marker=Path(sys.argv[2])
def successful_reply(action):
 return action[0]=="reply" and "ok" in json.loads(action[1])
def record_memory(intent):
 values={"rss_kib":resource.getrusage(resource.RUSAGE_SELF).ru_maxrss}
 status=Path("/proc/self/status")
 if status.exists():
  for line in status.read_text().splitlines():
   if line.startswith(("VmHWM:","VmRSS:","RssAnon:")):
    name,value,*_=line.split();values[name.rstrip(":")+"_kib"]=int(value)
 marker.with_name("server-memory-"+intent["operation_id"]+".json").write_text(json.dumps(values))
def endpoint_request(handle,data):
 global request
 request=json.loads(data)
 action=original_request(handle,data)
 if request["op"]=="capabilities" and successful_reply(action) and marker.with_name("unsupported-profile").exists():
  kind,body,size=action
  value=json.loads(body);value["ok"]["profile"]="unsupported"
  action=kind,json.dumps(value,sort_keys=True,separators=(",",":"),ensure_ascii=True).encode("ascii"),size
 if request["op"] in ("publish","publish_batch") and successful_reply(action):
  record_memory(request["intent"])
  if marker.exists(): marker.unlink();os._exit(0)
 return action
def endpoint_advance(handle,data):
 action=original_advance(handle,data)
 piece_marker=marker.with_name("drop-piece")
 if request.get("op")=="put" and request.get("kind")=="pieces" and successful_reply(action) and piece_marker.exists():
  piece_marker.unlink();os._exit(0)
 return action
wire.core.endpoint_request=endpoint_request
wire.core.endpoint_advance=endpoint_advance
raise SystemExit(main(["--map-size",sys.argv[3],"serve",sys.argv[1]]))
''')
    import shlex
    endpoint = shlex.join((sys.executable, "-IB", str(wrapper), str(peer), str(marker), str(MAP)))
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
        listener.bind(("127.0.0.1", 0)); listener.listen(10); listener.settimeout(0.2)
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
        thread = Thread(target=accept, daemon=True); thread.start()
        try:
            yield config, marker
        finally:
            done.append(True); thread.join()
            for child in children:
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill(); child.wait()
