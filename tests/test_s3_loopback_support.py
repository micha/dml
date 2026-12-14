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


def signed_headers(port, path, body, *, omit=(), changes=None, method="PUT"):
    headers = {"Host": f"127.0.0.1:{port}", "x-amz-date": "20261205T120000Z",
               "x-amz-content-sha256": hashlib.sha256(body).hexdigest(),
               "x-amz-checksum-sha256": b64encode(hashlib.sha256(body).digest()).decode(),
               "If-None-Match": "*", "Content-Length": str(len(body))}
    headers.update(changes or {})
    signed = sorted(name.lower() for name in headers if name.lower() not in {*omit, "content-length"})
    normalized = {name.lower(): value for name, value in headers.items()}
    canonical = "".join(name + ":" + normalized[name] + "\n" for name in signed)
    address = fixture.urlsplit(path)
    query = "&".join(fixture.quote(key, safe="-_.~") + "=" + fixture.quote(value, safe="-_.~")
                     for key, value in sorted(fixture.parse_qsl(address.query, keep_blank_values=True)))
    request = "\n".join((method, fixture.quote(fixture.unquote(address.path), safe="/-_.~"), query,
                         canonical, ";".join(signed), normalized["x-amz-content-sha256"]))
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

    def test_gc_list_prefix_pagination_delete_and_denial(self):
        from xml.etree import ElementTree as XML
        with TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
            orphan = "repository/pieces/" + "a" * 64
            for key, body in ((orphan, b"orphan"), ("repository/metadata.json", b"{}"),
                              ("repository-neighbor/keep", b"protected")):
                stored = server.objects / key
                stored.parent.mkdir(parents=True, exist_ok=True)
                stored.write_bytes(body)
            def request(method, path):
                headers = signed_headers(server.server_port, path, b"", method=method)
                with closing(HTTPConnection("127.0.0.1", server.server_port, timeout=20)) as connection:
                    connection.request(method, path, b"", headers)
                    reply = connection.getresponse()
                    return reply.status, reply.read()
            path = "/dml-full-fixture?list-type=2&prefix=repository%2F&max-keys=1"
            status, data = request("GET", path)
            self.assertEqual(status, 200)
            root = XML.fromstring(data)
            ns = {"s3": "http://s3.amazonaws.com/doc/2006-03-01/"}
            self.assertEqual(root.findtext("s3:IsTruncated", namespaces=ns), "true")
            self.assertEqual(root.findtext("s3:Contents/s3:Key", namespaces=ns), "repository/metadata.json")
            cursor = root.findtext("s3:NextContinuationToken", namespaces=ns)
            status, data = request("GET", path + "&continuation-token=" + cursor)
            root = XML.fromstring(data)
            self.assertEqual(root.findtext("s3:Contents/s3:Key", namespaces=ns), orphan)
            self.assertEqual(root.findtext("s3:IsTruncated", namespaces=ns), "false")
            server.fault = "gc-delete-denied"
            self.assertEqual(request("DELETE", "/dml-full-fixture/" + orphan)[0], 403)
            self.assertTrue((server.objects / orphan).exists())
            self.assertEqual(request("DELETE", "/dml-full-fixture/" + orphan)[0], 204)
            self.assertFalse((server.objects / orphan).exists())
            self.assertEqual((server.objects / "repository/metadata.json").read_bytes(), b"{}")
            self.assertEqual((server.objects / "repository-neighbor/keep").read_bytes(), b"protected")
            server.fault = "gc-list-denied"
            self.assertEqual(request("GET", path)[0], 403)
            self.assertTrue(all(row["sigv4_valid"] for row in fixture.wire_snapshot(server)))

    def test_signed_inclusive_range_responses_and_full_get_unchanged(self):
        with TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
            data = b"range\n\x00payload" * 20000
            path = "/dml-full-fixture/repository/pieces/range"
            stored = server.objects / "repository/pieces/range"
            stored.parent.mkdir(parents=True)
            stored.write_bytes(data)
            for bounds in (None, (0, 0), (len(data) - 1, len(data) - 1), (0, len(data) - 1),
                           (fixture.BLOCK - 1, fixture.BLOCK + 3)):
                with self.subTest(bounds=bounds):
                    changes = {"Range": f"bytes={bounds[0]}-{bounds[1]}"} if bounds else {}
                    headers = signed_headers(server.server_port, path, b"", method="GET", changes=changes)
                    with closing(HTTPConnection("127.0.0.1", server.server_port, timeout=20)) as connection:
                        connection.request("GET", path, b"", headers)
                        reply = connection.getresponse()
                        expected = data[bounds[0]:bounds[1] + 1] if bounds else data
                        self.assertEqual(reply.status, 206 if bounds else 200)
                        self.assertEqual(reply.getheader("Content-Range"),
                                         f"bytes {bounds[0]}-{bounds[1]}/{len(data)}" if bounds else None)
                        self.assertEqual(reply.getheader("Content-Length"), str(len(expected)))
                        self.assertEqual(reply.read(), expected)
                    row = fixture.wire_snapshot(server)[-1]
                    self.assertTrue(row["sigv4_valid"])
                    self.assertEqual(row["range"], changes.get("Range"))
                    self.assertEqual(row["request_body_bytes"], 0)
                    self.assertEqual(row["response_body_bytes"], len(expected))

    def test_unsigned_range_is_out_of_band_fixture_failure(self):
        with TemporaryDirectory() as tmp, fixture.s3_server(Path(tmp)) as server:
            path = "/dml-full-fixture/repository/pieces/range"
            stored = server.objects / "repository/pieces/range"
            stored.parent.mkdir(parents=True)
            stored.write_bytes(b"abcdef")
            headers = signed_headers(server.server_port, path, b"", method="GET",
                                     changes={"Range": "bytes=1-3"}, omit=("range",))
            with closing(HTTPConnection("127.0.0.1", server.server_port, timeout=20)) as connection:
                connection.request("GET", path, b"", headers)
                reply = connection.getresponse()
                self.assertEqual(reply.status, 500)
                reply.read()
            self.assertTrue(fixture.wire_snapshot(server)[0]["sigv4_valid"])
            self.assertEqual(len(server.failures), 1)
            self.assertIn("Range must be signed", server.failures[0])
            server.failures.clear()  # The fixture rejection is the negative control.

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
                    # Model a separate checkout explicitly: TMPDIR may be inside
                    # the real checkout, but this fake module represents an
                    # installed wheel, not a source import.
                    isolated = {**env, "DML_S3_LOOPBACK_SOURCE": str(work / "source-checkout")}
                    with patch.dict(os.environ, isolated), patch.dict(sys.modules, modules), \
                         patch("importlib.metadata.distribution", return_value=installed):
                        self.assertEqual(fixture.adapter_main(), 0)
            rows = [json.loads(line) for line in (work / "s3-adapter-wrapper/audit.jsonl").read_text().splitlines()]
            self.assertEqual([row["event"] for row in rows], ["adapter", "client", "violation"])
            self.assertIn("egress", rows[-1]["message"])


if __name__ == "__main__":
    unittest.main()
