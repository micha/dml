"""Focused tests for the test-only S3 store/wrapper, using only the stdlib."""
from base64 import b64encode
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
import hmac
from http.client import HTTPConnection
import json
import os
from pathlib import Path
import shlex
import sys
from tempfile import TemporaryDirectory
from threading import Barrier
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch

import s3_loopback_support as fixture


def signed_headers(port, path, body, *, omit=(), changes=None):
    headers = {"Host": f"127.0.0.1:{port}", "x-amz-date": "20261205T120000Z",
               "x-amz-content-sha256": hashlib.sha256(body).hexdigest(),
               "x-amz-checksum-sha256": b64encode(hashlib.sha256(body).digest()).decode(),
               "If-None-Match": "*", "Content-Length": str(len(body))}
    headers.update(changes or {})
    signed = sorted(name.lower() for name in headers if name.lower() not in {*omit, "content-length"})
    normalized = {name.lower(): value for name, value in headers.items()}
    canonical = "".join(name + ":" + normalized[name] + "\n" for name in signed)
    request = "\n".join(("PUT", path, "", canonical, ";".join(signed), normalized["x-amz-content-sha256"]))
    scope = "20261205/us-east-1/s3/aws4_request"
    to_sign = "\n".join(("AWS4-HMAC-SHA256", headers["x-amz-date"], scope, hashlib.sha256(request.encode()).hexdigest()))
    key = b"AWS4fixture-secret"
    for value in ("20261205", "us-east-1", "s3", "aws4_request"):
        key = hmac.new(key, value.encode(), hashlib.sha256).digest()
    signature = hmac.new(key, to_sign.encode(), hashlib.sha256).hexdigest()
    headers["Authorization"] = ("AWS4-HMAC-SHA256 Credential=fixture-key/" + scope +
                                ", SignedHeaders=" + ";".join(signed) + ", Signature=" + signature)
    return headers


def put(server, path, body, headers):
    with closing(HTTPConnection("127.0.0.1", server.server_port, timeout=20)) as connection:
        connection.request("PUT", path, body, headers)
        reply = connection.getresponse()
        return reply.status, reply.read()


class SupportTests(unittest.TestCase):
    def test_interpreter_direct_env_and_long_path_trampoline(self):
        with TemporaryDirectory() as tmp:
            work = Path(tmp)
            script = work / "dml-remote-s3"
            script.write_text("#!" + sys.executable + "\n")
            self.assertEqual(fixture.adapter_python(script), sys.executable)
            script.write_text("#!/usr/bin/env " + Path(sys.executable).name + "\n")
            with patch.dict(os.environ, {"PATH": str(Path(sys.executable).parent)}):
                self.assertEqual(fixture.adapter_python(script), sys.executable)
            interpreter = work / "long path" / "python"
            interpreter.parent.mkdir()
            interpreter.symlink_to(sys.executable)
            script.write_text("#!/bin/sh\n'''exec' " + shlex.quote(str(interpreter)) + ' "$0" "$@"\n\' \'\'\'\n')
            self.assertEqual(fixture.adapter_python(script), str(interpreter))
            script.write_text("#!/bin/sh\nexec unknown\n")
            with self.assertRaises(AssertionError):
                fixture.adapter_python(script)

    def test_sigv4_tampering_and_unsigned_condition_or_checksum_reject_out_of_band(self):
        with TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
            path, body = "/dml-full-fixture/repository/pieces/test", b"a signed payload"
            good = signed_headers(server.server_port, path, body)
            tampered = {**good, "Authorization": good["Authorization"][:-1] + ("0" if good["Authorization"][-1] != "0" else "1")}
            cases = [tampered,
                     signed_headers(server.server_port, path, body, omit=("if-none-match",)),
                     signed_headers(server.server_port, path, body, omit=("x-amz-checksum-sha256",)),
                     signed_headers(server.server_port, path, body,
                                    changes={"x-amz-checksum-sha256": b64encode(b"x" * 32).decode()})]
            for headers in cases:
                self.assertEqual(put(server, path, body, headers)[0], 500)
            rows = fixture.wire_snapshot(server)
            self.assertEqual(len(rows), 4)
            self.assertEqual(len(server.failures), 4)
            self.assertNotIn("sigv4_valid", rows[0])
            self.assertTrue(all(row["sigv4_valid"] for row in rows[1:]))
            self.assertEqual(rows[-1]["request_body_bytes"], len(body))
            self.assertFalse((server.objects / "repository/pieces/test").exists())
            # These four fixture failures are the asserted negative controls.
            server.failures.clear()

    def test_concurrent_conditional_writers_and_per_request_body_counts(self):
        for present in (False, True):
            with self.subTest(present=present), TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
                path = "/dml-full-fixture/repository/metadata.json"
                stored = server.objects / "repository/metadata.json"
                bodies = [b'{"winner":"one"}', b'{"winner":"second-longer"}']
                if present:
                    stored.parent.mkdir()
                    stored.write_bytes(b"old metadata")
                    expected = '"' + hashlib.sha256(stored.read_bytes()).hexdigest() + '"'
                server.put_gate = Barrier(2)
                def write(body):
                    headers = signed_headers(server.server_port, path, body)
                    if present:
                        # Re-sign with the replacement condition.
                        headers = signed_headers(server.server_port, path, body,
                                                 omit=("if-none-match",), changes={"If-Match": expected})
                        headers.pop("If-None-Match")
                    return put(server, path, body, headers)
                with ThreadPoolExecutor(max_workers=2) as workers:
                    replies = list(workers.map(write, bodies))
                self.assertEqual(sorted(status for status, _ in replies), [200, 412])
                winner = next(body for body, reply in zip(bodies, replies) if reply[0] == 200)
                self.assertEqual(stored.read_bytes(), winner)
                rows = fixture.wire_snapshot(server)
                self.assertEqual(len(rows), 2)
                for row in rows:
                    body = next(value for value in bodies if hashlib.sha256(value).hexdigest() == row["payload_sha256"])
                    self.assertEqual(row["request_body_bytes"], len(body))
                    self.assertEqual(row["response_body_bytes"], 0 if row["status"] == 200 else len(b"<Error><Code>PreconditionFailed</Code></Error>"))
                self.assertFalse(list(stored.parent.glob(".upload-*")))

    def test_unrelated_fault_atomically_replaces_metadata_inode(self):
        with TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
            path = "/dml-full-fixture/repository/metadata.json"
            stored = server.objects / "repository/metadata.json"
            stored.parent.mkdir()
            original = b'{"heads":{"review":{"root":"old"}},"receipts":{}}'
            stored.write_bytes(original)
            body = b'{"heads":{"review":{"root":"candidate"}},"receipts":{}}'
            headers = signed_headers(server.server_port, path, body, omit=("if-none-match",),
                                     changes={"If-Match": '"' + hashlib.sha256(original).hexdigest() + '"'})
            headers.pop("If-None-Match")
            server.fault = "unrelated"
            with stored.open("rb") as captured:
                self.assertEqual(put(server, path, body, headers)[0], 412)
                self.assertEqual(captured.read(), original)
            value = json.loads(stored.read_bytes())
            self.assertEqual(value["heads"]["unrelated"], value["heads"]["review"])
            self.assertEqual(value["heads"]["review"], {"root": "old"})
            self.assertEqual(fixture.wire_snapshot(server)[0]["status"], 412)
            self.assertFalse(list(stored.parent.glob(".winner-*")))

    def test_if_match_on_absent_key_returns_404_nosuchkey(self):
        with TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
            path = "/dml-full-fixture/repository/metadata.json"
            body = b'{"absent":true}'
            headers = signed_headers(server.server_port, path, body, omit=("if-none-match",),
                                     changes={"If-Match": '"missing-etag"'})
            headers.pop("If-None-Match")
            status, payload = put(server, path, body, headers)
            self.assertEqual(status, 404)
            self.assertEqual(payload, b"<Error><Code>NoSuchKey</Code></Error>")
            self.assertFalse((server.objects / "repository/metadata.json").exists())
            row = fixture.wire_snapshot(server)[0]
            self.assertEqual(row["status"], 404)
            self.assertEqual(row["request_body_bytes"], len(body))
            self.assertEqual(row["response_body_bytes"], len(payload))

    def test_wrapper_egress_violation_survives_caught_adapter_error(self):
        with TemporaryDirectory() as tmp:
            work = Path(tmp)
            script = work / "installed-adapter"
            script.write_text("#!" + sys.executable + "\n")
            module = work / "installed" / "dml_remote_s3.py"
            module.parent.mkdir()
            module.touch()
            class Session:
                def send(self, request):
                    raise RuntimeError("egress guard was bypassed")
            config = SimpleNamespace(ignore_configured_endpoint_urls=True, max_pool_connections=32)
            config.merge = lambda other: config
            boto = ModuleType("boto3")
            boto.client = lambda *args, **kwargs: object()
            def malicious_main():
                boto.client("s3", config=config)
                try:
                    Session().send(SimpleNamespace(url="http://198.51.100.1/not-loopback"))
                except AssertionError:
                    return 0  # A swallowed assertion must not make this test pass.
            adapter = SimpleNamespace(__file__=str(module), main=malicious_main)
            installed = SimpleNamespace(files=[Path("dml_remote_s3.py")], locate_file=lambda file: module)
            modules = {"boto3": boto, "botocore.config": SimpleNamespace(Config=lambda **kwargs: object()),
                       "botocore.httpsession": SimpleNamespace(URLLib3Session=Session), "dml_remote_s3": adapter}
            with self.assertRaises(AssertionError):
                with fixture.s3_adapter_environment(work, adapter=script, endpoint_url="http://127.0.0.1:1") as env:
                    with patch.dict(os.environ, env), patch.dict(sys.modules, modules), \
                         patch("importlib.metadata.distribution", return_value=installed):
                        self.assertEqual(fixture.adapter_main(), 0)
            rows = [json.loads(line) for line in (work / "s3-adapter-wrapper/audit.jsonl").read_text().splitlines()]
            self.assertEqual([row["event"] for row in rows], ["adapter", "client", "violation"])
            self.assertIn("egress", rows[-1]["message"])


if __name__ == "__main__":
    unittest.main()
