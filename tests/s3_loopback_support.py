"""Test-only installed S3 adapter wrapper and conditional SigV4 HTTP store.

No endpoint/fault hooks are added to either installed package. The executable on
PATH imports dml_remote_s3 using the interpreter named by the installed adapter.
"""
from base64 import b64decode, b64encode
from contextlib import contextmanager
import hashlib
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import ipaddress
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import socket
from tempfile import NamedTemporaryFile
from threading import Barrier, Condition, Lock, Thread
from urllib.parse import parse_qsl, quote, unquote, urlsplit
from xml.sax.saxutils import escape

BUCKET = "dml-full-fixture"
REGION = "us-east-1"
BLOCK = 64 << 10


def hash_stream(stream):
    digest, size = hashlib.sha256(), 0
    while data := stream.read(BLOCK):
        digest.update(data)
        size += len(data)
    return digest.hexdigest(), size


def file_hash(path):
    with path.open("rb") as stream:
        return hash_stream(stream)


def replace_bytes(path, data):
    with NamedTemporaryFile(dir=path.parent, prefix=".winner-", delete=False) as stream:
        temporary = Path(stream.name)
        try:
            stream.write(data)
            stream.close()
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)


def verify_sigv4(method, path, headers):
    """Verify the real SDK signature with this fixture's public dummy secret."""
    auth = headers.get("Authorization", "")
    match = re.fullmatch(r"AWS4-HMAC-SHA256 Credential=fixture-key/([0-9]{8})/us-east-1/s3/aws4_request, "
                         r"SignedHeaders=([a-z0-9;-]+), Signature=([0-9a-f]{64})", auth)
    assert match, "missing or malformed fixture SigV4 Authorization"
    date, signed, signature = match.groups()
    names = signed.split(";")
    assert names == sorted(set(names)) and "host" in names and "x-amz-date" in names
    assert all(headers.get(name) is not None for name in names)
    canonical_headers = "".join(name + ":" + re.sub(r"\s+", " ", headers[name].strip()) + "\n" for name in names)
    address = urlsplit(path)
    canonical_path = quote(unquote(address.path), safe="/-_.~")
    query = "&".join(quote(key, safe="-_.~") + "=" + quote(value, safe="-_.~")
                     for key, value in sorted(parse_qsl(address.query, keep_blank_values=True)))
    payload = headers.get("x-amz-content-sha256")
    assert payload == "UNSIGNED-PAYLOAD" or (payload and re.fullmatch(r"[0-9a-f]{64}", payload))
    request = "\n".join((method, canonical_path, query, canonical_headers, signed, payload))
    timestamp = headers["x-amz-date"]
    assert re.fullmatch(date + r"T[0-9]{6}Z", timestamp)
    scope = date + "/us-east-1/s3/aws4_request"
    to_sign = "\n".join(("AWS4-HMAC-SHA256", timestamp, scope, hashlib.sha256(request.encode()).hexdigest()))
    key = b"AWS4fixture-secret"
    for value in (date, REGION, "s3", "aws4_request"):
        key = hmac.new(key, value.encode(), hashlib.sha256).digest()
    expected = hmac.new(key, to_sign.encode(), hashlib.sha256).hexdigest()
    assert hmac.compare_digest(expected, signature), "invalid SigV4 signature"
    return names, payload


class Counter:
    def __init__(self, stream):
        self.stream, self.count = stream, 0

    def read(self, size=-1):
        data = self.stream.read(size)
        self.count += len(data)
        return data

    def write(self, data):
        count = self.stream.write(data)
        self.count += count
        return count

    def __getattr__(self, name):
        return getattr(self.stream, name)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def end_headers(self):
        super().end_headers()
        # HTTP's preliminary 100-continue precedes dispatch/body counting.
        if isinstance(self.wfile, Counter):
            self.header_bytes = self.wfile.count

    def reply(self, status, data=b"", length=None, **headers):
        # A HEAD is no longer processing once its reply is ready. Decrement
        # before sending it, so the client's next task cannot overlap only
        # with this handler's bookkeeping and spuriously exceed worker count.
        with self.server.lock:
            if self.command == "HEAD" and not self.head_finished:
                self.server.head_active -= 1
                self.head_finished = True
            self.wire.update(status=status, content_range=headers.get("Content_Range"),
                             content_length=len(data) if length is None else length)
        self.send_response(status)
        self.send_header("Content-Length", str(len(data) if length is None else length))
        self.send_header("Connection", "close")
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)
        self.close_connection = True

    def disconnect(self):
        self.close_connection = True
        self.connection.shutdown(socket.SHUT_RDWR)
        self.connection.close()

    def dispatch(self):
        original_in, original_out = self.rfile, self.wfile
        self.rfile, self.wfile = Counter(original_in), Counter(original_out)
        self.header_bytes = 0
        self.wire = {"method": self.command, "key": unquote(urlsplit(self.path).path).removeprefix(f"/{BUCKET}/"),
                     "query": dict(parse_qsl(urlsplit(self.path).query)),
                     "if_match": self.headers.get("If-Match"),
                     "if_none": self.headers.get("If-None-Match"),
                     "authorization": self.headers.get("Authorization", ""),
                     "checksum_mode": self.headers.get("x-amz-checksum-mode"),
                     "checksum_sha256": self.headers.get("x-amz-checksum-sha256"),
                     "range": self.headers.get("Range")}
        head = self.command == "HEAD"
        self.head_finished = False
        with self.server.lock:
            # Keep this request's own row, never infer it from a shared list index.
            self.server.wire.append(self.wire)
            self.server.active += 1
            gate = None
            if head:
                self.server.head_active += 1
                self.server.head_peak = max(self.server.head_peak, self.server.head_active)
                # Manifests are probed scalarly before the first piece batch.
                if self.server.head_gate_remaining and "/packs/" in self.wire["key"]:
                    self.server.head_gate_remaining -= 1
                    gate = self.server.head_gate
            elif self.command == "GET" and self.wire["range"] is not None and self.server.range_gate_remaining:
                self.server.range_gate_remaining -= 1
                gate = self.server.range_gate
        try:
            if gate is not None:
                gate.wait(timeout=15)
            self.handle_store()
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True
        except Exception as error:
            with self.server.lock:
                self.server.failures.append(repr(error))
            self.reply(500, b"<Error><Code>FixtureError</Code></Error>")
        finally:
            with self.server.lock:
                self.wire.update(request_body_bytes=self.rfile.count,
                                 response_body_bytes=self.wfile.count - self.header_bytes)
                if head and not self.head_finished:
                    self.server.head_active -= 1
                self.server.active -= 1
                self.server.condition.notify_all()
            self.rfile, self.wfile = original_in, original_out

    def consume_fault(self, name):
        with self.server.lock:
            if self.server.fault == name:
                self.server.fault = None
                return True
        return False

    def handle_store(self):
        key = self.wire["key"]
        signed, payload_hash = verify_sigv4(self.command, self.path, self.headers)
        with self.server.lock:
            self.wire["sigv4_valid"] = True
            self.wire["payload_sha256"] = payload_hash
        if self.consume_fault("redirect"):
            self.reply(301, b"<Error><Code>PermanentRedirect</Code></Error>",
                       x_amz_bucket_region="us-west-2", Content_Type="application/xml")
            return
        query = self.wire["query"]
        if self.command == "GET" and query.get("list-type") == "2":
            assert urlsplit(self.path).path in (f"/{BUCKET}", f"/{BUCKET}/")
            assert query.keys() <= {"list-type", "prefix", "max-keys", "continuation-token", "encoding-type"}
            prefix, limit = query["prefix"], int(query["max-keys"])
            assert prefix.endswith("/") and 1 <= limit <= 128
            if self.consume_fault("gc-list-denied"):
                self.reply(403, b"<Error><Code>AccessDenied</Code></Error>")
                return
            keys = sorted((file.relative_to(self.server.objects).as_posix()
                           for file in self.server.objects.rglob("*") if file.is_file()
                           and file.relative_to(self.server.objects).as_posix().startswith(prefix)), key=lambda key: key.encode("utf-8"))
            start = int(query.get("continuation-token", "0"))
            end = min(start + limit, len(keys))
            quoted = query.get("encoding-type") == "url"
            def text(value):
                return escape(quote(value, safe="/") if quoted else value)
            rows = "".join("<Contents><Key>" + text(key) + "</Key><Size>" + str((self.server.objects / key).stat().st_size)
                           + "</Size></Contents>" for key in keys[start:end])
            body = ('<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/">'
                    + "<Name>" + BUCKET + "</Name><Prefix>" + text(prefix) + "</Prefix>"
                    + ("<EncodingType>url</EncodingType>" if quoted else "")
                    + "<MaxKeys>" + str(limit) + "</MaxKeys><KeyCount>" + str(end - start) + "</KeyCount>"
                    + "<IsTruncated>" + str(end < len(keys)).lower() + "</IsTruncated>" + rows
                    + ("<NextContinuationToken>" + str(end) + "</NextContinuationToken>" if end < len(keys) else "")
                    + "</ListBucketResult>").encode()
            self.reply(200, body, Content_Type="application/xml")
            return
        assert urlsplit(self.path).path.startswith(f"/{BUCKET}/") and not key.startswith("/")
        assert all(part not in ("", ".", "..") for part in key.split("/"))
        path = self.server.objects / key
        if self.command == "DELETE":
            assert re.search(r"/packs/[0-9a-f]{64}$", key), "unsafe GC delete key"
            if self.consume_fault("gc-delete-denied"):
                self.reply(403, b"<Error><Code>AccessDenied</Code></Error>")
                return
            path.unlink(missing_ok=True)
            if self.consume_fault("gc-delete-lost-ack"):
                self.disconnect()
            else:
                self.reply(204)
            return
        if self.command in ("GET", "HEAD"):
            assert payload_hash in ("UNSIGNED-PAYLOAD", hashlib.sha256(b"").hexdigest())
            if self.command == "HEAD":
                assert self.wire["checksum_mode"] == "ENABLED"
            try:
                stream = path.open("rb")
            except FileNotFoundError:
                self.reply(404, b"<Error><Code>NoSuchKey</Code></Error>")
                return
            # Hash and serve one open inode, even if a concurrent CAS replaces it.
            with stream:
                digest, size = hash_stream(stream)
                headers = {"ETag": '"' + digest + '"'}
                if self.command == "HEAD":
                    headers.update(x_amz_checksum_sha256=b64encode(bytes.fromhex(digest)).decode(),
                                   x_amz_checksum_type="FULL_OBJECT")
                start, end, status = 0, size - 1, 200
                byte_range = self.wire["range"]
                if byte_range is not None:
                    assert self.command == "GET" and "range" in signed, "Range must be signed"
                    match = re.fullmatch(r"bytes=([0-9]+)-([0-9]+)", byte_range)
                    assert match, "only explicit inclusive ranges are supported"
                    start, end = map(int, match.groups())
                    if not 0 <= start <= end < size:
                        self.reply(416, b"<Error><Code>InvalidRange</Code></Error>")
                        return
                    status = 206
                    headers["Content_Range"] = f"bytes {start}-{end}/{size}"
                length = end - start + 1
                send_length, extra = length, b""
                if byte_range is not None:
                    if self.consume_fault("range-ignore"):
                        status, start, send_length, length = 200, 0, size, size
                        headers.pop("Content_Range")
                    elif self.consume_fault("range-status"):
                        status = 200
                    elif self.consume_fault("range-missing"):
                        headers.pop("Content_Range")
                    elif self.consume_fault("range-malformed"):
                        headers["Content_Range"] = f"bytes {start}-{end}/*"
                    elif self.consume_fault("range-start"):
                        headers["Content_Range"] = f"bytes {start + 1}-{end}/{size}"
                    elif self.consume_fault("range-end"):
                        headers["Content_Range"] = f"bytes {start}-{end + 1}/{size}"
                    elif self.consume_fault("range-total"):
                        headers["Content_Range"] = f"bytes {start}-{end}/{end}"
                    elif self.consume_fault("range-large-total"):
                        headers["Content_Range"] = f"bytes {start}-{end}/{(2 << 30) + 1}"
                    elif self.consume_fault("range-truncated"):
                        send_length -= 1
                    elif self.consume_fault("range-extra"):
                        length += 1
                        extra = b"!"
                    elif self.consume_fault("range-zero"):
                        length = send_length = 0
                    elif self.consume_fault("range-oversized"):
                        length = (2 << 30) + 1
                elif self.command == "GET" and self.consume_fault("full-partial"):
                    status = 206
                    headers["Content_Range"] = f"bytes 0-{end}/{size}"
                self.reply(status, length=length, **headers)
                if self.command == "GET":
                    stream.seek(start)
                    remaining = send_length
                    while remaining:
                        data = stream.read(min(BLOCK, remaining))
                        assert data
                        self.wfile.write(data)
                        remaining -= len(data)
                    if extra:
                        self.wfile.write(extra)
            return
        assert self.command == "PUT"
        checksum = self.wire["checksum_sha256"]
        assert checksum and bool(self.wire["if_match"]) != bool(self.wire["if_none"])
        assert "x-amz-checksum-sha256" in signed
        assert ("if-match" if self.wire["if_match"] else "if-none-match") in signed
        size = int(self.headers["Content-Length"])
        assert size > 0
        path.parent.mkdir(parents=True, exist_ok=True)
        actual = hashlib.sha256()
        with NamedTemporaryFile(dir=path.parent, prefix=".upload-", delete=False) as output:
            temp = Path(output.name)
            try:
                remaining = size
                while remaining:
                    data = self.rfile.read(min(BLOCK, remaining))
                    assert data
                    actual.update(data)
                    output.write(data)
                    remaining -= len(data)
                output.close()
                assert actual.digest() == b64decode(checksum, validate=True)
                assert payload_hash in ("UNSIGNED-PAYLOAD", actual.hexdigest())
                if self.server.put_gate is not None:
                    self.server.put_gate.wait(timeout=15)
                metadata = key.endswith("/metadata.json")
                with self.server.lock:
                    # Conditional comparison and publication are one store operation.
                    # Upload spools are unique even for competing same-key writers.
                    def take_fault(name):
                        if self.server.fault == name:
                            self.server.fault = None
                            return True
                        return False
                    if metadata and take_fault("repack-writer"):
                        value = json.loads(path.read_bytes())
                        value["heads"]["repack-rival"] = value["heads"]["review"]
                        replace_bytes(path, json.dumps(value, sort_keys=True, separators=(",", ":")).encode())
                    if metadata and take_fault("unrelated"):
                        value = json.loads(path.read_bytes())
                        value["heads"]["unrelated"] = value["heads"]["review"]
                        replace_bytes(path, json.dumps(value, sort_keys=True, separators=(",", ":")).encode())
                    if self.wire["if_match"] and not path.exists():
                        status = 404
                    elif (self.wire["if_none"] == "*" and path.exists()) or (
                        self.wire["if_match"]
                        and self.wire["if_match"] != '"' + file_hash(path)[0] + '"'
                    ):
                        status = 412
                    elif metadata and take_fault("conflict"):
                        status = 409
                    else:
                        status = 200
                    if status == 200:
                        temp.replace(path)
                        lost = (metadata and take_fault("lost_ack")) or (
                            "/packs/" in key and take_fault("piece_ack"))
                if status != 200:
                    body = {
                        404: b"<Error><Code>NoSuchKey</Code></Error>",
                        412: b"<Error><Code>PreconditionFailed</Code></Error>",
                        409: b"<Error><Code>ConditionalRequestConflict</Code></Error>",
                    }[status]
                    self.reply(status, body)
                elif lost:
                    self.disconnect()
                else:
                    self.reply(200, ETag='"' + actual.hexdigest() + '"')
            finally:
                temp.unlink(missing_ok=True)

    do_GET = do_HEAD = do_PUT = do_DELETE = dispatch


class StoreServer(ThreadingHTTPServer):
    daemon_threads = False
    request_queue_size = 64

    def handle_error(self, request, address):
        import sys
        with self.lock:
            self.failures.append(repr(sys.exc_info()[1]))
        super().handle_error(request, address)


def wire_snapshot(server, start=0):
    """Only report completed requests, including their final body counters."""
    with server.condition:
        assert server.condition.wait_for(lambda: server.active == 0, timeout=20), "HTTP request did not finish"
        return [dict(row) for row in server.wire[start:]]


@contextmanager
def s3_server(work):
    with StoreServer(("127.0.0.1", 0), Handler) as server:
        server.objects = work / "s3-objects"
        server.objects.mkdir()
        server.wire, server.failures, server.fault = [], [], None
        server.lock = Lock()
        server.condition = Condition(server.lock)
        server.active = 0
        server.head_active = server.head_peak = server.head_gate_remaining = 0
        server.head_gate = server.put_gate = server.range_gate = None
        server.range_gate_remaining = 0
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()
            server.server_close()  # Wait for request threads before saving observations.
            (work / "s3-wire.json").write_text(json.dumps(server.wire, indent=2))
            assert not server.failures, server.failures


@contextmanager
def head_concurrency(server, workers):
    """Force overlap for one batch, rather than infer parallelism from timings."""
    with server.lock:
        assert not server.head_active and not server.head_gate_remaining
        server.head_peak = 0
        server.head_gate_remaining = workers
        server.head_gate = Barrier(workers)
    try:
        yield
        wire_snapshot(server)
        with server.lock:
            assert server.head_gate_remaining == 0, "head_batch did not reach every worker"
            assert server.head_peak == workers, (server.head_peak, workers)
    finally:
        with server.lock:
            server.head_gate.abort()
            server.head_gate_remaining = 0
            server.head_gate = None


@contextmanager
def range_concurrency(server, sessions):
    """Require independent adapter sessions to overlap their first ranged GET."""
    with server.lock:
        assert not server.range_gate_remaining and server.range_gate is None
        server.range_gate_remaining = sessions
        server.range_gate = Barrier(sessions)
    try:
        yield
        wire_snapshot(server)
        with server.lock:
            assert server.range_gate_remaining == 0, "ranged sessions did not overlap"
    finally:
        with server.lock:
            server.range_gate.abort()
            server.range_gate_remaining = 0
            server.range_gate = None


def adapter_python(executable):
    """Resolve normal/env shebangs and pip's long-path /bin/sh trampoline."""
    executable = Path(executable).absolute()
    lines = executable.read_text().splitlines()[:4]
    assert lines and lines[0].startswith("#!"), f"not a Python console script: {executable}"
    command = shlex.split(lines[0][2:])
    if Path(command[0]).name in ("sh", "bash"):
        match = next((re.fullmatch(r"'''exec' (.+) \"\$0\" \"\$@\"", line)
                      for line in lines[1:] if line.startswith("'''exec' ")), None)
        assert match, f"unrecognized console-script trampoline: {executable}"
        command = shlex.split(match[1])
    elif Path(command[0]).name == "env":
        command = command[1:]
        if command and command[0] == "-S":
            command = command[1:]
    assert len(command) == 1 and Path(command[0]).name.startswith("python"), command
    interpreter = shutil.which(command[0])
    assert interpreter, f"missing adapter interpreter: {command[0]}"
    # Do not resolve venv Python symlinks: that would lose its installed packages.
    return str(Path(interpreter).absolute())


@contextmanager
def s3_adapter_environment(work, server=None, adapter=None, endpoint_url=None):
    work = Path(work).absolute()
    executable = adapter or shutil.which("dml-remote-s3")
    assert executable, "install dml-remote-s3 or pass --s3-adapter"
    interpreter = adapter_python(executable)
    endpoint_url = endpoint_url or f"http://127.0.0.1:{server.server_port}"
    address = urlsplit(endpoint_url)
    assert address.scheme == "http" and ipaddress.ip_address(address.hostname).is_loopback
    assert address.port and address.path in ("", "/") and not address.query and not address.fragment
    assert address.username is None and address.password is None
    wrapper = work / "s3-adapter-wrapper"
    wrapper.mkdir()
    driver = wrapper / "driver.py"
    shutil.copyfile(__file__, driver)
    command = wrapper / "dml-remote-s3"
    command.write_text("#!/bin/sh\nexec " + shlex.join((interpreter, "-IB", str(driver))) + ' "$@"\n')
    command.chmod(0o755)
    audit = wrapper / "audit.jsonl"
    env = {"PATH": str(wrapper) + os.pathsep + os.environ.get("PATH", ""),
           "DML_S3_LOOPBACK_URL": endpoint_url, "DML_S3_LOOPBACK_AUDIT": str(audit),
           "DML_S3_LOOPBACK_PYTHON": interpreter,
           "DML_S3_LOOPBACK_SOURCE": str(Path(__file__).resolve().parents[1]),
           "AWS_EC2_METADATA_DISABLED": "true"}
    try:
        yield env
    finally:
        rows = [json.loads(line) for line in audit.read_text().splitlines()] if audit.exists() else []
        assert rows, "test wrapper was not executed"
        assert not [row for row in rows if row["event"] == "violation"], rows
        assert any(row["event"] == "client" for row in rows), "no real SDK client was created"


def adapter_main():
    """Child-only test patch, before importing the installed adapter entry point."""
    import boto3
    from botocore.config import Config
    from botocore.httpsession import URLLib3Session

    audit_path = os.environ["DML_S3_LOOPBACK_AUDIT"]
    endpoint = os.environ["DML_S3_LOOPBACK_URL"]

    def audit(event, **values):
        data = json.dumps({"event": event, "pid": os.getpid(), **values}, sort_keys=True).encode() + b"\n"
        descriptor = os.open(audit_path, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
        try:
            os.write(descriptor, data)
        finally:
            os.close(descriptor)

    def require(condition, message):
        if not condition:
            audit("violation", message=message)
            raise AssertionError(message)

    client, send = boto3.client, URLLib3Session.send

    def local_client(service, **kwargs):
        require(service == "s3", "fixture only permits S3")
        config = kwargs.pop("config", None)
        require(config is not None and config.ignore_configured_endpoint_urls is True,
                "configured endpoints were not disabled")
        require("endpoint_url" not in kwargs, "adapter supplied an endpoint override")
        audit("client", max_pool_connections=config.max_pool_connections,
              ignore_configured_endpoint_urls=config.ignore_configured_endpoint_urls)
        config = config.merge(Config(s3={"addressing_style": "path"}, proxies={}))
        return client(service, **kwargs, config=config, endpoint_url=endpoint,
                      aws_access_key_id="fixture-key", aws_secret_access_key="fixture-secret")

    def local_send(session, request):
        target, allowed = urlsplit(request.url), urlsplit(endpoint)
        require((target.scheme, target.netloc) == (allowed.scheme, allowed.netloc),
                "fixture forbids SDK egress: " + request.url)
        return send(session, request)

    boto3.client, URLLib3Session.send = local_client, local_send
    import dml_remote_s3
    from importlib.metadata import distribution
    module = Path(dml_remote_s3.__file__).resolve()
    require(Path(os.sys.executable).absolute() == Path(os.environ["DML_S3_LOOPBACK_PYTHON"]),
            "wrapper did not use the selected adapter interpreter")
    require(not module.is_relative_to(Path(os.environ["DML_S3_LOOPBACK_SOURCE"])),
            "adapter was imported from the source checkout")
    installed = distribution("dml-remote-s3")
    require(any(str(file) == "dml_remote_s3.py" and installed.locate_file(file).resolve() == module
                for file in installed.files or []), "adapter is not an installed wheel module")
    audit("adapter", executable=os.sys.executable, module=str(module))
    status = dml_remote_s3.main()
    # External process-lifecycle fault AFTER the real installed adapter finishes
    # its acknowledged close. No endpoint/library publication is simulated.
    marker = os.environ.get("DML_S3_LOOPBACK_CLOSE_MARKER")
    if status == 0 and marker is not None and Path(marker).exists():
        Path(marker).unlink()
        return 7
    return status


if __name__ == "__main__":
    raise SystemExit(adapter_main())
