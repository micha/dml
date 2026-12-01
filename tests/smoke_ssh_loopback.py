"""Exercise the installed DML endpoint over a private OpenSSH loopback socket."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import pwd
import shlex
import shutil
import socket
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core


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
def transaction(path, mode=core.TXN_READ):
    repo = core.repo_open(path, mode == core.TXN_WRITE)
    try:
        txn = core.txn_begin(repo, mode)
        try:
            yield txn
        finally:
            core.txn_abort(txn)
    finally:
        core.repo_close(repo)


def seed(path, value):
    with transaction(path, core.TXN_WRITE) as txn:
        def put(kind, *args):
            return core.txn_put_object(txn, kind, core.object_encode(kind, *args))

        datum = core.txn_put_datum(txn, core.datum_encode(core.DATUM_I64, value))
        node = put(core.REC_NODE, core.NODE_LITERAL, datum)
        dag = put(core.REC_DAG, node)
        tree = put(core.REC_TREE, b"snapshot", dag)
        tip = put(core.REC_COMMIT, tree)
        core.txn_ref_create(txn, b"main", tip)
        core.txn_commit(txn)
        return tip


def read_snapshot(txn, tip):
    def view(kind, object_id):
        return core.object_decode(core.txn_get_object(txn, kind, object_id))

    _, tree, _ = view(core.REC_COMMIT, tip)
    tree_view, _, _ = view(core.REC_TREE, tree)
    dag, _ = core.object_view_entry(tree_view, 0)
    _, node, _ = view(core.REC_DAG, dag)
    _, datum, _ = view(core.REC_NODE, node)
    payload, kind = core.datum_decode(core.txn_get_datum(txn, datum))
    if kind != core.DATUM_I64:
        raise ValueError("unexpected transferred datum kind")
    return int.from_bytes(payload, "little", signed=True)


def stop(process):
    if process.poll() is None:
        process.kill()
    process.wait()


def exchange(listener, sshd, server_config, command, log_file, env):
    # Start sshd in inetd mode on the accepted socket. Keep the listening socket
    # reserved for the entire test; there is no close/rebind window or readiness probe.
    client = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    try:
        with listener.accept()[0] as connection:
            server = subprocess.Popen([sshd, "-i", "-e", "-f", server_config],
                                      stdin=connection, stdout=connection, stderr=log_file)
        try:
            stdout, stderr = client.communicate(timeout=15)
            server.wait(timeout=5)
            return subprocess.CompletedProcess(command, client.returncode, stdout, stderr)
        finally:
            stop(server)
    finally:
        stop(client)
        client.stdout.close()
        client.stderr.close()


def expect(label, result, code, stdout=b"", diagnostic=b""):
    if result.returncode != code or result.stdout != stdout or diagnostic not in result.stderr:
        raise RuntimeError(f"{label}: exit={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}")
    print(f"{label}: passed")


def smoke(work, listener, sshd, user):
    local, peer, receiver = (work / name for name in ("local", "peer", "receiver"))
    local_tip, peer_tip, receiver_tip = seed(local, 7), seed(peer, 42), seed(receiver, 11)
    host_key, member, outsider = (work / name for name in ("host", "member", "outsider"))
    host_pub, member_pub = keygen(host_key), keygen(member)
    keygen(outsider)
    authorized, known, unknown = (work / name for name in ("authorized_keys", "known_hosts", "unknown_hosts"))
    endpoint = shlex.join([sys.executable, "-IB", "-m", "daggerml.ssh_transfer", "serve", str(peer)])
    authorized.write_text(f"restrict,command={ssh_quote(endpoint)} {member_pub}\n", encoding="utf-8")
    host, port = listener.getsockname()
    known.write_text(f"[{host}]:{port} {host_pub}\n", encoding="ascii")
    unknown.touch()
    server_config = work / "sshd_config"
    server_config.write_text(
        f"HostKey {ssh_quote(host_key)}\nAuthorizedKeysFile {ssh_quote(authorized)}\nAllowUsers {ssh_quote(user)}\n"
        "StrictModes no\nUsePAM no\nAuthenticationMethods publickey\nPubkeyAuthentication yes\n"
        "PasswordAuthentication no\nKbdInteractiveAuthentication no\n"
        "DisableForwarding yes\nPermitTunnel no\nPermitTTY no\nPermitUserRC no\nPermitUserEnvironment no\n",
        encoding="utf-8",
    )
    env = {**os.environ, "LC_ALL": "C"}
    # Resolve the same real ssh and ssh-keygen on PATH as the documented client.
    subprocess.run([sshd, "-t", "-f", server_config], env=env, check=True, timeout=10)

    def config(name, identity, known_hosts):
        path = work / name
        path.write_text(
            f"Host dml-loopback\n  HostName {host}\n  Port {port}\n  User {ssh_quote(user)}\n"
            f"  IdentityFile {ssh_quote(identity)}\n  UserKnownHostsFile {ssh_quote(known_hosts)}\n"
            "  IdentitiesOnly yes\n  IdentityAgent none\n  GlobalKnownHostsFile none\n"
            "  BatchMode yes\n  StrictHostKeyChecking yes\n  ConnectTimeout 5\n",
            encoding="utf-8",
        )
        return path

    trusted = config("trusted", member, known)
    untrusted_host = config("untrusted-host", member, unknown)
    untrusted_user = config("untrusted-user", outsider, known)
    with (work / "sshd.log").open("w+b") as log:
        def run(command):
            return exchange(listener, sshd, server_config, command, log, env)

        def dml(ssh_config, *args):
            return run([sys.executable, "-IB", "-m", "daggerml.ssh_transfer",
                        "--ssh-config", ssh_config, "--timeout", "10", *args])

        try:
            expected = local_tip.hex().encode("ascii") + b"\n"
            expect("authenticated push", dml(trusted, "push", local, "main", "dml-loopback", "review", "absent"),
                   0, expected)
            expect("authenticated tip", dml(trusted, "tip", "dml-loopback", "review"), 0, expected)
            expect("authenticated fetch", dml(trusted, "fetch", "dml-loopback", "review", receiver, "upstream", "absent"),
                   0, expected)
            expect("unknown host key", dml(untrusted_host, "tip", "dml-loopback", "review"),
                   1, diagnostic=b"Host key verification failed")
            expect("unauthorized client key", dml(untrusted_user, "tip", "dml-loopback", "review"),
                   1, diagnostic=b"Permission denied (publickey)")
            expect("forced command rejects unexpected token",
                   run(["ssh", "-F", trusted, "-T", "dml-loopback", "dml-unexpected-command"]),
                   1, diagnostic=b"server: restricted command required")
            with transaction(peer) as txn:
                if (core.txn_ref_get(txn, b"main"), core.txn_ref_get(txn, b"review")) != (peer_tip, local_tip):
                    raise ValueError("unexpected peer heads after push")
            with transaction(receiver) as txn:
                tracked = core.txn_tracking_ref_get(txn, b"upstream", b"review")
                if (core.txn_ref_get(txn, b"main"), tracked, read_snapshot(txn, tracked)) != (receiver_tip, local_tip, 7):
                    raise ValueError("unexpected receiver head, tracking tip, or transferred datum")
        except Exception:
            log.seek(0)
            print(log.read().decode("utf-8", errors="replace"), file=sys.stderr, end="")
            raise
    print("Independent peer and receiver readback: passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sshd", default=shutil.which("sshd"), help="path to an OpenSSH server binary")
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("run the smoke as a normal unprivileged account")
    if not args.sshd or not all(shutil.which(tool) for tool in ("ssh", "ssh-keygen")):
        parser.error("require ssh, ssh-keygen and sshd (use --sshd if it is not on PATH)")
    # Keep the SSH config paths independent of caller temp-directory settings.
    with TemporaryDirectory(prefix="dml-openssh-", dir="/tmp") as temp, socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(12)
        smoke(Path(temp), listener, Path(args.sshd).resolve(), pwd.getpwuid(os.geteuid()).pw_name)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, core.Error, subprocess.SubprocessError) as error:
        raise SystemExit(f"OpenSSH loopback smoke failed: {error}") from error
