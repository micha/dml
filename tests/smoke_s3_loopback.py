"""Exercise the installed S3 command through the real SDK on loopback only."""

from contextlib import redirect_stderr, redirect_stdout
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, HTTPServer
from io import StringIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread
from unittest.mock import patch
from urllib.parse import urlsplit

import boto3
from botocore.config import Config
from botocore.httpsession import URLLib3Session
from daggerml import core, s3_transfer

from recorded_call_fixtures import literal, put, transaction
from s3_fixture import BUCKET, METADATA, PREFIX, REGION, ServiceError, Store, blob_key, checksum


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def reply(self, status, body=b"", **headers):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.close_connection = True
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.end_headers()
        self.wfile.write(body)

    def dispatch(self):
        store = self.server.store
        key = urlsplit(self.path).path.removeprefix(f"/{BUCKET}/")
        self.server.wire.append((self.command, key, self.headers.get("If-Match"), self.headers.get("If-None-Match")))
        try:
            auth = self.headers.get("Authorization", "")
            if not auth.startswith("AWS4-HMAC-SHA256 ") or f"/{REGION}/s3/" not in auth:
                raise ValueError("missing SDK SigV4 authorization")
            if self.command in ("GET", "HEAD"):
                if self.server.redirect:
                    body = b"<Error><Code>PermanentRedirect</Code></Error>"
                    self.reply(301, body, x_amz_bucket_region="us-west-2", Content_Type="application/xml")
                    return
                response = store.get_object(Bucket=BUCKET, Key=key)
                self.reply(200, response["Body"].read(), ETag=response["ETag"])
            else:
                body = self.rfile.read(int(self.headers["Content-Length"]))
                if self.headers.get("x-amz-checksum-sha256") != checksum(body):
                    raise ValueError("SDK sent wrong SHA-256 checksum")
                signed = auth.partition("SignedHeaders=")[2].partition(",")[0].split(";")
                checks = [name for name in ("if-match", "if-none-match") if self.headers.get(name) is not None]
                if len(checks) != 1 or checks[0] not in signed or "x-amz-checksum-sha256" not in signed:
                    raise ValueError("SDK did not sign the conditional checksum PUT")
                response = store.put_object(Bucket=BUCKET, Key=key, Body=body, ChecksumSHA256=checksum(body),
                                            IfMatch=self.headers.get("If-Match"), IfNoneMatch=self.headers.get("If-None-Match"))
                self.reply(200, ETag=response["ETag"])
        except ServiceError as error:
            status = error.response["ResponseMetadata"]["HTTPStatusCode"]
            self.reply(status, f"<Error><Code>{error}</Code></Error>".encode("ascii"), Content_Type="application/xml")
        except ConnectionResetError:
            # Complete the server write but provide no HTTP status line.
            self.close_connection = True
        except Exception as error:
            self.server.failures.append(str(error))
            self.reply(500, b"<Error><Code>FixtureError</Code></Error>", Content_Type="application/xml")

    do_GET = do_HEAD = do_PUT = dispatch


def seed(path, ref, value, *parents):
    with transaction(path, core.TXN_WRITE, create=True) as txn:
        root = literal(txn, core.DATUM_I64, value)
        dag = put(txn, core.REC_DAG, root)
        tree = put(txn, core.REC_TREE, b"snapshot", dag)
        tip = put(txn, core.REC_COMMIT, tree, *parents)
        core.txn_ref_create(txn, ref, tip)
        core.txn_commit(txn)
    return tip


def run(server, path):
    source, dest = path / "source", path / "destination"
    a = seed(source, b"a", 1)
    b = seed(source, b"b", 2, a)
    old = seed(dest, b"local", 3)
    intent, bundle = path / "intent.json", path / "commit.dmlb"
    common = ("--bucket", BUCKET, "--prefix", PREFIX, "--region", REGION)
    calls = server.wire
    remote_host = f"127.0.0.1:{server.server_port}"
    client = boto3.client
    send = URLLib3Session.send

    def local_sdk(service, **kwargs):
        if service != "s3":
            raise ValueError("unexpected SDK service")
        config = kwargs.pop("config")
        assert config.ignore_configured_endpoint_urls
        config = config.merge(Config(s3={"addressing_style": "path"}, proxies={}))
        return client(service, **kwargs, config=config, endpoint_url=f"http://{remote_host}",
                      aws_access_key_id="fixture-key", aws_secret_access_key="fixture-secret")

    def local_send(session, request):
        address = urlsplit(request.url)
        if (address.scheme, address.netloc) != ("http", remote_host):
            raise ValueError("SDK attempted to leave the loopback fixture")
        return send(session, request)

    def command(args, *, result=None, status=None, local_error=False, prefix=common):
        out, err = StringIO(), StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = s3_transfer.main([*prefix, *map(str, args)])
        if local_error:
            assert code == 1 and out.getvalue() == "" and err.getvalue(), (args, code, err.getvalue())
        elif status is None:
            assert (code, out.getvalue(), err.getvalue()) == (0, f"{result.hex()}\n", ""), (args, err.getvalue())
        else:
            assert code == 1 and out.getvalue() == "" and err.getvalue().strip().endswith(": " + status), (
                args, code, err.getvalue())
        assert not server.failures, server.failures

    with patch.object(boto3, "client", local_sdk), patch.object(URLLib3Session, "send", local_send):
        command(("prepare", source, a.hex(), "main", "absent", "initial", intent, bundle), result=a)
        assert calls == []  # Preparing is offline.
        saved = intent.read_bytes(), bundle.read_bytes()
        command(("prepare", source, b.hex(), "main", "absent", "other-id", intent, bundle), local_error=True)
        command(("receipt", intent), status="invalid_argument", prefix=(*common[:-3], PREFIX + "-wrong", *common[-2:]))
        assert calls == [] and (intent.read_bytes(), bundle.read_bytes()) == saved
        command(("receipt", intent), status="not_found")
        assert calls == [("GET", METADATA, None, None)]
        calls.clear()
        server.store.publish_fault = "lost_ack"
        command(("push-receipt", intent, bundle), status="outcome_unknown")
        digest = sha256(saved[1]).hexdigest()
        assert calls == [("GET", METADATA, None, None), ("PUT", blob_key(digest), None, "*"),
                         ("GET", blob_key(digest), None, None), ("PUT", METADATA, None, "*")], calls
        assert json.loads(server.store.path(METADATA).read_bytes())["receipts"]["initial"]["root"] == a.hex()
        etag = server.store.etags[METADATA]
        calls.clear()
        command(("push", source, b.hex(), "main", a.hex()), result=b)
        assert [call for call in calls if call[0] == "PUT" and call[1] == METADATA] == [("PUT", METADATA, etag, None)]
        calls.clear()
        source.rename(path / "retired-source")
        bundle.rename(path / "saved-bundle.dmlb")
        command(("receipt", intent), result=a)
        (path / "saved-bundle.dmlb").rename(bundle)
        command(("push-receipt", intent, bundle), result=a)
        assert calls == [("GET", METADATA, None, None)] * 2
        command(("fetch", "main", b.hex(), dest, "origin", "absent"), result=b)
        with transaction(dest) as txn:
            assert core.txn_ref_get(txn, b"local") == old
            assert core.txn_tracking_ref_get(txn, b"origin", b"main") == b
        calls.clear()
        server.redirect = True
        command(("tip", "main"), status="wrong_region")
        assert calls == [("GET", METADATA, None, None)], calls


def main():
    with TemporaryDirectory(prefix="dml-s3-sdk-") as tmp, HTTPServer(("127.0.0.1", 0), Handler) as server:
        path = Path(tmp)
        server.store = Store(path / "objects")
        server.wire = []
        server.failures = []
        server.redirect = False
        worker = Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            run(server, path)
        finally:
            server.shutdown()
            worker.join()
    print(f"S3 SDK loopback passed (boto3 {boto3.__version__})")


if __name__ == "__main__":
    main()
