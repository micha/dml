"""Exercise installed DML transfer and recorded scale over private OpenSSH loopback."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import pwd
import re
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


@contextmanager
def loopback(work, sshd, user, peer, *, drop_first_reply=False):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(12)
        with endpoint(work, listener, sshd, user, peer, drop_first_reply=drop_first_reply) as client:
            yield client


@contextmanager
def endpoint(work, listener, sshd, user, peer, *, drop_first_reply):
    host_key, member, outsider = (work / name for name in ("host", "member", "outsider"))
    host_pub, member_pub = keygen(host_key), keygen(member)
    keygen(outsider)
    authorized, known, unknown = (work / name for name in ("authorized_keys", "known_hosts", "unknown_hosts"))
    endpoint = shlex.join([sys.executable, "-IB", "-m", "daggerml.ssh_transfer", "serve", str(peer)])
    if drop_first_reply:
        marker = work / "drop-first-reply"
        marker.touch()
        marker_arg = shlex.quote(str(marker))
        # Only the test forced command redirects stdout; the real server still
        # reads the request through authenticated OpenSSH and exits normally.
        endpoint = (f"if test -f {marker_arg}; then rm -- {marker_arg} && {endpoint} >/dev/null; "
                    f"else {endpoint}; fi")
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

        try:
            yield run, trusted, untrusted_host, untrusted_user
        except Exception:
            log.seek(0)
            print(log.read().decode("utf-8", errors="replace"), file=sys.stderr, end="")
            raise


def smoke(work, sshd, user):
    local, peer, receiver = (work / name for name in ("local", "peer", "receiver"))
    local_tip, peer_tip, receiver_tip = seed(local, 7), seed(peer, 42), seed(receiver, 11)
    with loopback(work, sshd, user, peer) as (run, trusted, untrusted_host, untrusted_user):
        def dml(ssh_config, *args):
            return run([sys.executable, "-IB", "-m", "daggerml.ssh_transfer",
                        "--ssh-config", ssh_config, "--timeout", "10", *args])

        expected = id_line(local_tip)
        expect("authenticated exact push",
               dml(trusted, "push", local, "dml-loopback", "review", "absent", "--source-id", local_tip.hex()),
               0, expected)
        expect("authenticated tip", dml(trusted, "tip", "dml-loopback", "review"), 0, expected)
        expect("authenticated exact fetch",
               dml(trusted, "fetch", "dml-loopback", "review", receiver, "upstream", "absent",
                   "--source-id", local_tip.hex()), 0, expected)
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
        replace_head(peer, b"review", peer_tip)
        unchanged_rejection("authenticated exact fetch refuses a moved head", receiver,
                            lambda: dml(trusted, "fetch", "dml-loopback", "review", receiver, "upstream",
                                        local_tip.hex(), "--source-id", local_tip.hex()), b"source: invalid_state")
        with transaction(receiver) as txn:
            tracked = core.txn_tracking_ref_get(txn, b"upstream", b"review")
            if (core.txn_ref_get(txn, b"main"), tracked, read_snapshot(txn, tracked)) != (receiver_tip, local_tip, 7):
                raise ValueError("unexpected receiver head, tracking tip, or transferred datum")
    print("Independent peer and receiver readback: passed")


def smoke_push_receipt(work, sshd, user):
    local, peer = (work / name for name in ("sender", "peer"))
    selected, peer_main = seed(local, 17), seed(peer, 88)
    identity = "loopback-push"
    command = ("push-receipt", local, selected.hex(), "dml-loopback", "review", "absent", identity)
    operands = work / "lookup.json"
    local_bytes = (local / "data.mdb").read_bytes()
    peer_data = peer / "data.mdb"
    with loopback(work, sshd, user, peer, drop_first_reply=True) as (run, trusted, _, _):
        def dml(*args):
            return run([sys.executable, "-IB", "-m", "daggerml.ssh_transfer",
                        "--ssh-config", trusted, "--timeout", "10", *args])

        expect("receipted OpenSSH push with dropped reply", dml(*command, "--save-lookup", operands), 1,
               diagnostic=b"transport: outcome_unknown")
        with transaction(peer, core.TXN_WRITE) as txn:
            if core.txn_ref_get(txn, b"review") != selected:
                raise RuntimeError("push did not publish before losing its acknowledgment")
            core.txn_ref_update(txn, b"review", peer_main)
            if core.txn_collect_garbage(txn) != 5:
                raise RuntimeError("collection did not reclaim the old bundle exactly")
            core.txn_commit(txn)
        with transaction(peer) as txn:
            missing(core.txn_get_object, txn, core.REC_COMMIT, selected)
        retained = peer_data.read_bytes()
        expect("historical push retry over real OpenSSH after collection", dml(*command), 0, id_line(selected))
        expect("OpenSSH tip still names the unrelated replacement", dml("tip", "dml-loopback", "review"),
               0, id_line(peer_main))
        expect("OpenSSH receipt ID collisions reject", dml(*command[:4], "other", *command[5:]),
               1, diagnostic=b"remote: invalid_state")
        offline = local.rename(local.with_suffix(".offline"))
        expect("historical lookup over real OpenSSH without the source", dml("lookup-receipt", "dml-loopback", operands),
               0, id_line(selected))

    example = Path(__file__).resolve().parents[1] / "examples" / "filesystem_sync.py"
    local_lookup = subprocess.run([sys.executable, "-IB", example, "lookup-receipt", peer, operands],
                                  capture_output=True, timeout=10)
    expect("same receiver receipt over the filesystem without the source", local_lookup, 0, id_line(selected))
    if peer_data.read_bytes() != retained or (offline / "data.mdb").read_bytes() != local_bytes:
        raise RuntimeError("lookup, retry or rejection changed committed repository bytes")


def id_line(commit):
    return commit.hex().encode("ascii") + b"\n"


def receipt(label, result):
    if result.returncode != 0 or re.fullmatch(rb"[0-9a-f]{32}\n", result.stdout) is None:
        raise RuntimeError(f"{label}: exit={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}")
    return bytes.fromhex(result.stdout.decode("ascii"))


def missing(operation, *args):
    try:
        operation(*args)
    except core.Error as error:
        if error.args[0] == "not_found":
            return
        raise
    raise RuntimeError(f"expected {operation.__name__} to report missing {args[-1]!r}")


def replace_head(repo, ref, commit):
    with transaction(repo, core.TXN_WRITE) as txn:
        core.txn_ref_update(txn, ref, commit)
        core.txn_commit(txn)


def recorded_tree(txn, commit, entry, parent_count):
    view, tree, parents = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, commit))
    tree_view, _, entries = core.object_decode(core.txn_get_object(txn, core.REC_TREE, tree))
    if parents != parent_count or entries != 1:
        raise RuntimeError(f"unexpected recorded commit or tree shape for {entry!r}")
    dag, name = core.object_view_entry(tree_view, 0)
    if name != entry:
        raise RuntimeError(f"unexpected recorded tree entry {name!r}; expected {entry!r}")
    return dag, tuple(core.object_view_parent(view, i) for i in range(parents))


def recorded_literal(txn, node, expected_kind):
    packed = core.txn_get_object(txn, core.REC_NODE, node)
    _, datum, _ = core.object_decode(packed)
    value, kind = core.datum_decode(core.txn_get_datum(txn, datum))
    if packed != core.object_encode(core.REC_NODE, core.NODE_LITERAL, datum) or kind != expected_kind:
        raise RuntimeError("expected a recorded literal of the requested kind")
    return value


def read_scale(txn, result, request, producer, implementation):
    dag, parents = recorded_tree(txn, result, b"requested-scale-v1", 1)
    request_dag, request_parents = recorded_tree(txn, request, b"scale-request-v1", 1)
    sum_dag, _ = recorded_tree(txn, producer, b"recorded-sum-v1", 0)
    if (parents, request_parents) != ((request,), (producer,)):
        raise RuntimeError("scale does not retain the selected request and producer as sole parents")
    edge = core.txn_lookup_node(txn, dag, b"input")
    if core.txn_get_object(txn, core.REC_NODE, edge) != core.object_encode(core.REC_NODE, core.NODE_SUBDAG, sum_dag):
        raise RuntimeError("scale input is not a sub-DAG edge to the exact producer DAG")
    for call in (request_dag, dag):
        version = core.txn_lookup_node(txn, call, b"implementation")
        if recorded_literal(txn, version, core.DATUM_STRING) != implementation:
            raise RuntimeError("request or result recorded the wrong implementation")
    _, sum_root, _ = core.object_decode(core.txn_get_object(txn, core.REC_DAG, sum_dag))
    _, result_root, _ = core.object_decode(core.txn_get_object(txn, core.REC_DAG, dag))
    request_factor = core.txn_lookup_node(txn, request_dag, b"factor")
    factor = core.txn_lookup_node(txn, dag, b"factor")
    if request_factor != factor:
        raise RuntimeError("result did not retain the recorded request factor")
    return tuple(int.from_bytes(recorded_literal(txn, node, core.DATUM_I64), "little", signed=True)
                 for node in (sum_root, factor, result_root))


def unchanged_rejection(label, repo, action, diagnostic):
    data = repo / "data.mdb"
    before = data.read_bytes()
    expect(label, action(), 1, diagnostic=diagnostic)
    if data.read_bytes() != before:
        raise RuntimeError(f"{label}: rejection changed committed bytes")


def smoke_recorded_scale(work, sshd, user):
    origin, worker = work / "origin", work / "worker"
    origin_main, worker_main = seed(origin, 11), seed(worker, 42)
    example = Path(__file__).resolve().parents[1] / "examples" / "recorded_calls.py"

    def cmd(*args):
        return [sys.executable, "-IB", example, *args]

    def recorded(*args, stdout=subprocess.PIPE):
        return subprocess.run(cmd(*args), stdout=stdout, stderr=subprocess.PIPE, timeout=15, cwd=work)

    producer = receipt("record producer", recorded("record-sum", origin, "producer", "7", "5"))
    plan, decoy_plan = (receipt(f"record {pin}", recorded("request-scale", origin, "producer", producer.hex(),
                                                        pin, "3", "--implementation", version))
                        for pin, version in (("pending", "example.scale@2"), ("decoy-plan", "example.scale@1")))
    with transaction(origin) as txn:
        _, (request, saved_main) = recorded_tree(txn, plan, b"scale-plan-v1", 2)
        _, (decoy_request, _) = recorded_tree(txn, decoy_plan, b"scale-plan-v1", 2)
        if saved_main != origin_main or request == decoy_request:
            raise RuntimeError("fixture needs the saved main and two distinct requests for the same sum and factor")
    source_data = origin / "data.mdb"
    before_dispatch = source_data.read_bytes()
    worker_data = worker / "data.mdb"
    with loopback(work, sshd, user, worker) as (run, trusted, _, _):
        def over_ssh(*args):
            return run(cmd(*args, "--ssh-config", trusted, "--timeout", "10"))

        def fetch(label, selected, expected):
            return over_ssh("fetch-scale-result", "dml-loopback", "result", origin, label, selected.hex(), expected)

        for pin, plan_id, head, selected in (("pending", plan, "incoming", request),
                                             ("decoy-plan", decoy_plan, "decoy-incoming", decoy_request)):
            expect(f"SSH dispatch {pin}", over_ssh("push-scale-request", origin, pin, plan_id.hex(), "dml-loopback",
                                                   head, "absent"), 0, id_line(selected))
        if source_data.read_bytes() != before_dispatch:
            raise RuntimeError("dispatch changed the source repository")
        with transaction(worker) as txn:
            if (core.txn_ref_get(txn, b"main"), core.txn_ref_get(txn, b"incoming"),
                    core.txn_ref_get(txn, b"decoy-incoming")) != (worker_main, request, decoy_request):
                raise RuntimeError("dispatch did not stage only the selected portable requests")
            missing(core.txn_ref_get, txn, b"result")
            for local_only in (plan, decoy_plan, origin_main):
                missing(core.txn_get_object, txn, core.REC_COMMIT, local_only)

        result = receipt("run selected request locally",
                         recorded("work-scale", worker, "incoming", request.hex(), "result"))
        decoy = receipt("run decoy request locally",
                        recorded("work-scale", worker, "decoy-incoming", decoy_request.hex(), "decoy-result"))
        with transaction(worker) as txn:
            selected_values = read_scale(txn, result, request, producer, b"example.scale@2")
            decoy_values = read_scale(txn, decoy, decoy_request, producer, b"example.scale@1")
            if selected_values != (12, 3, 36) or decoy_values != selected_values or result == decoy:
                raise RuntimeError("fixture needs equal-valued results with distinct request provenance")
        before_fetch = worker_data.read_bytes()
        expect("SSH fetch selected result", fetch("worker", result, "absent"), 0, id_line(result))
        if worker_data.read_bytes() != before_fetch:
            raise RuntimeError("fetch changed the worker repository")
        replace_head(worker, b"result", decoy)
        unchanged_rejection("SSH fetch refuses a moved result", origin,
                            lambda: fetch("worker", result, result.hex()),
                            b"worker head does not point to the selected result commit")
        expect("SSH fetch exact decoy result under a separate label", fetch("decoy", decoy, "absent"), 0, id_line(decoy))

    # There is no accepting socket or reachable worker at its configured path now.
    offline = worker.rename(work / "offline-worker")
    offline_data = (offline / "data.mdb").read_bytes()
    with transaction(origin) as txn:
        if (core.txn_ref_get(txn, b"main"), core.txn_ref_get(txn, b"pending"),
                core.txn_tracking_ref_get(txn, b"worker", b"result"),
                core.txn_tracking_ref_get(txn, b"decoy", b"result")) != (origin_main, plan, result, decoy):
            raise RuntimeError("fetch did not isolate tracking refs from heads and the selected plan")
        missing(core.txn_ref_get, txn, b"result")
        missing(core.txn_ref_get, txn, b"returned")

    selected = (origin, "pending", plan.hex(), "worker", "result", result.hex())
    before_inspect = source_data.read_bytes()
    report = recorded("inspect-tracked-scale", *selected)
    if report.returncode != 0 or source_data.read_bytes() != before_inspect:
        raise RuntimeError(f"offline inspection failed or wrote data: {report.stderr!r}")
    inspected = json.loads(report.stdout)
    saved = inspected.pop("expected_main")
    identities = (inspected["commit"], inspected["request_commit"], inspected["producer_commit"])
    scale = inspected["calls"][1]
    if (identities != (result.hex(), request.hex(), producer.hex()) or saved != origin_main.hex() or
            scale["implementation"] != "example.scale@2" or scale["result"]["value"] != 36):
        raise RuntimeError("offline inspection did not report the exact recorded scale and lineage")
    print("Offline inspection: passed")

    unchanged_rejection("offline publication refuses stale tracking", origin,
                        lambda: recorded("publish-tracked-scale", *selected[:3], "decoy", "result", result.hex()),
                        b"tracking ref does not point to the selected result commit")
    unchanged_rejection("offline publication refuses equal-valued wrong request", origin,
                        lambda: recorded("publish-tracked-scale", *selected[:3], "decoy", "result", decoy.hex()),
                        b"expected request commit")
    publication = ("publish-tracked-scale", *selected, "--receipt-ref", "ack")
    replace_head(origin, b"main", producer)
    unchanged_rejection("offline publication refuses stale main", origin,
                        lambda: recorded(*publication), b"main does not point to the expected commit")
    replace_head(origin, b"main", origin_main)
    # Let the real child finish and commit, but discard its acknowledgment.
    expect("offline guarded publication with stdout discarded", recorded(*publication, stdout=subprocess.DEVNULL),
           0, stdout=None)
    with transaction(origin) as txn:
        ack = core.txn_ref_get(txn, b"ack")
        if core.txn_ref_get(txn, b"main") != result or core.txn_tracking_ref_get(txn, b"worker", b"result") != result:
            raise RuntimeError("publication did not advance main and preserve tracking before retry")
        missing(core.txn_ref_get, txn, b"pending")
    before_retry = source_data.read_bytes()
    expect("offline retry returns the original result", recorded(*publication), 0, id_line(result))
    if source_data.read_bytes() != before_retry:
        raise RuntimeError("offline receipt retry changed committed bytes")

    collected = recorded("collect", origin)
    if collected.returncode != 0 or int(collected.stdout) <= 0:
        raise RuntimeError(f"collection did not remove the consumed plan: {collected.stderr!r}")
    with transaction(origin) as txn:
        if (core.txn_ref_get(txn, b"main"), core.txn_ref_get(txn, b"decoy-plan"),
                core.txn_tracking_ref_get(txn, b"worker", b"result"),
                core.txn_tracking_ref_get(txn, b"decoy", b"result")) != (result, decoy_plan, result, decoy):
            raise RuntimeError("publication did not set main and preserve unrelated refs")
        missing(core.txn_ref_get, txn, b"pending")
        missing(core.txn_get_object, txn, core.REC_COMMIT, plan)
        if read_scale(txn, result, request, producer, b"example.scale@2") != (12, 3, 36):
            raise RuntimeError("published result, factor, or producer did not survive collection")
    readback = recorded("inspect", origin)
    if readback.returncode != 0 or json.loads(readback.stdout) != inspected:
        raise RuntimeError(f"offline readback after collection did not match inspection: {readback.stderr!r}")
    print("Offline readback after collection: passed")

    # Simulate a later fetch using an already-local bundle; the worker stays offline.
    repo = core.repo_open(origin, False)
    try:
        bundle = core.repo_export_commit(repo, decoy)
        core.repo_import_commit_tracking(repo, bundle, b"worker", b"result", result)
    finally:
        core.repo_close(repo)
    with transaction(origin, core.TXN_WRITE) as txn:
        core.txn_ref_update(txn, b"main", producer)
        core.txn_ref_create(txn, b"pending", decoy_plan)
        core.txn_commit(txn)
    collected = recorded("collect", origin)
    if collected.returncode != 0 or int(collected.stdout) <= 0:
        raise RuntimeError(f"collection did not remove obsolete history: {collected.stderr!r}")
    with transaction(origin) as txn:
        if (core.txn_ref_get(txn, b"main"), core.txn_ref_get(txn, b"pending"),
                core.txn_tracking_ref_get(txn, b"worker", b"result")) != (producer, decoy_plan, decoy):
            raise RuntimeError("fixture needs moved main, a reused pin and a changed tracking ref")
        missing(core.txn_get_object, txn, core.REC_COMMIT, result)
    before_retry = source_data.read_bytes()
    expect("offline retry after moved refs and collection", recorded(*publication), 0, id_line(result))
    info = recorded("inspect", origin, "ack")
    if info.returncode != 0 or json.loads(info.stdout) != {
        "commit": ack.hex(), "publication_kind": "scale-tracked-publication-v1", "plan_ref": "pending",
        "plan_commit": plan.hex(), "remote_label": "worker", "tracking_ref": "result", "result_commit": result.hex(),
    } or source_data.read_bytes() != before_retry:
        raise RuntimeError(f"offline retry or receipt inspection was not historical and read-only: {info.stderr!r}")
    if worker.exists() or (offline / "data.mdb").read_bytes() != offline_data:
        raise RuntimeError("offline inspection, publication, collection, or retry changed the worker")
    print("Historical receipt inspection and unchanged worker: passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sshd", default=shutil.which("sshd"), help="path to an OpenSSH server binary")
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("run the smoke as a normal unprivileged account")
    if not args.sshd or not all(shutil.which(tool) for tool in ("ssh", "ssh-keygen")):
        parser.error("require ssh, ssh-keygen and sshd (use --sshd if it is not on PATH)")
    # Keep the SSH config paths independent of caller temp-directory settings.
    sshd, user = Path(args.sshd).resolve(), pwd.getpwuid(os.geteuid()).pw_name
    with TemporaryDirectory(prefix="dml-openssh-", dir="/tmp") as temp:
        raw = Path(temp) / "raw-transfer"
        raw.mkdir()
        smoke(raw, sshd, user)
        receipts = Path(temp) / "guarded-push-receipts"
        receipts.mkdir()
        smoke_push_receipt(receipts, sshd, user)
        recorded = Path(temp) / "recorded-scale"
        recorded.mkdir()
        smoke_recorded_scale(recorded, sshd, user)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, core.Error, subprocess.SubprocessError) as error:
        raise SystemExit(f"OpenSSH loopback smoke failed: {error}") from error
