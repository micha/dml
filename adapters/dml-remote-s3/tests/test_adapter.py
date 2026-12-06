"""Hermetic SDK-call and framing checks; no credentials, network, or DML import."""

from base64 import b64encode
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import sys
from threading import Barrier, Lock
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import dml_remote_s3 as app

TARGET = {"bucket": "fixture-bucket", "prefix": "test/project", "region": "us-east-1"}


class ServiceError(Exception):
    def __init__(self, status, code="Failure", retries=0):
        self.response = {"Error": {"Code": code}, "ResponseMetadata": {
            "HTTPStatusCode": status, "RetryAttempts": retries}}


class BoundedBody(BytesIO):
    def read(self, size=-1):
        if not 0 < size <= app.BLOCK:
            raise AssertionError("unbounded SDK body read")
        return super().read(size)


class Client:
    def __init__(self):
        self.calls = []
        self.objects = {}
        self.error = None
        self.response = None
        self.closed = 0

    def close(self):
        self.closed += 1

    def head_object(self, **kwargs):
        self.calls.append(("head", kwargs))
        if self.error:
            raise self.error
        if self.response is not None:
            return self.response
        if kwargs["Key"] not in self.objects:
            raise ServiceError(404, "NoSuchKey")
        data = self.objects[kwargs["Key"]]
        return {"ContentLength": len(data), "ChecksumSHA256": b64encode(sha256(data).digest()).decode(),
                "ChecksumType": "FULL_OBJECT", "ResponseMetadata": {"HTTPStatusCode": 200}}

    def get_object(self, **kwargs):
        self.calls.append(("get", kwargs))
        if self.error:
            raise self.error
        if self.response is not None:
            return self.response
        if kwargs["Key"] not in self.objects:
            raise ServiceError(404, "NoSuchKey")
        data = self.objects[kwargs["Key"]]
        return {"ContentLength": len(data), "Body": BoundedBody(data), "ETag": '"opaque-etag"',
                "ResponseMetadata": {"HTTPStatusCode": 200}}

    def put_object(self, **kwargs):
        # SDK gets a bounded seekable spool, never a bytes-sized whole manifest.
        body = kwargs["Body"]
        assert hasattr(body, "seek")
        data = bytearray()
        while True:
            chunk = body.read(app.BLOCK)
            if not chunk:
                break
            data.extend(chunk)
        kwargs["Body"] = bytes(data)
        self.calls.append(("put", kwargs))
        if self.error:
            raise self.error
        self.objects[kwargs["Key"]] = bytes(data)
        return self.response or {"ResponseMetadata": {"HTTPStatusCode": 200, "RetryAttempts": 0}}


class AdapterTests(unittest.TestCase):
    def setUp(self):
        self.client = Client()
        self.remote = app.S3Store(TARGET, {}, lambda region: self.client)

    def assert_status(self, status, fn):
        with self.assertRaises(app.AdapterError) as caught:
            fn()
        self.assertEqual(caught.exception.status, status)

    def test_independent_package(self):
        self.assertFalse(any(name == "daggerml" or name.startswith("daggerml.") for name in sys.modules))
        pyproject = (Path(__file__).parents[1] / "pyproject.toml").read_text()
        self.assertNotIn("daggerml", pyproject)

    def test_capabilities_identity_options_not_durable(self):
        other = app.S3Store(TARGET, {"head_workers": 1}, lambda region: self.client)
        self.assertEqual(self.remote.capabilities(), other.capabilities())
        self.assertEqual(self.remote.capabilities()["limits"], {
            "object_max": 2 << 30, "metadata_max": 1 << 20, "batch_max": 256})
        for options in ({"endpoint_url": "https://evil"}, {"head_workers": 33}, {"head_workers": True}):
            self.assert_status("invalid_argument", lambda: app.S3Store(TARGET, options, lambda r: self.client))

    def test_head_checksum_and_missing_classification(self):
        self.client.objects["test/project/pieces/abc"] = b"sample"
        self.assertEqual(self.remote.head("pieces/abc"), {"exists": True, "size": 6,
                         "sha256": sha256(b"sample").hexdigest()})
        self.assertEqual(self.client.calls[-1], ("head", {"Bucket": TARGET["bucket"],
                         "Key": "test/project/pieces/abc", "ChecksumMode": "ENABLED"}))
        self.assertEqual(self.remote.head("pieces/missing"), {"exists": False})
        self.client.error = ServiceError(404, "NoSuchBucket")
        self.assert_status("transport_error", lambda: self.remote.head("pieces/missing"))
        self.client.error = None
        base = {"ContentLength": 6, "ChecksumSHA256": b64encode(sha256(b"sample").digest()).decode(),
                "ResponseMetadata": {"HTTPStatusCode": 200}}
        for change in ({"ChecksumSHA256": ""}, {"ChecksumSHA256": "?"}, {"ContentLength": True},
                       {"ChecksumType": "COMPOSITE"}, {"ContentLength": 0}):
            self.client.response = {**base, **change}
            self.assert_status("integrity_error", lambda: self.remote.head("pieces/abc"))

    def test_head_batch_concurrent_bounded_ordered(self):
        gate = Barrier(3, timeout=5)
        lock = Lock()
        active = 0
        peak = 0
        def head(key):
            nonlocal active, peak
            with lock:
                active += 1
                peak = max(peak, active)
            gate.wait()
            with lock:
                active -= 1
            return {"exists": True, "size": int(key.split("/")[-1]), "sha256": "0" * 64}
        remote = app.S3Store(TARGET, {"head_workers": 3}, lambda region: self.client)
        with patch.object(remote, "head", head):
            rows = remote.head_batch([f"pieces/{n}" for n in range(1, 7)])
        self.assertEqual([row["size"] for row in rows], list(range(1, 7)))
        self.assertEqual(peak, 3)
        for keys in ([], ["pieces/x"] * 257, ["../escape"]):
            self.assert_status("invalid_bounds" if len(keys) != 1 else "invalid_argument",
                               lambda: remote.head_batch(keys))

    def test_immutable_put_exact_condition_checksum_and_no_retry(self):
        body = b"z" * (app.BLOCK * 2 + 7)
        digest = sha256(body).hexdigest()
        self.assertEqual(self.remote.put("pieces/abc", len(body), digest, BytesIO(body)), {"created": True})
        _, call = self.client.calls[-1]
        self.assertEqual(call, {"Bucket": TARGET["bucket"], "Key": "test/project/pieces/abc",
            "Body": body, "ContentLength": len(body), "ChecksumSHA256": b64encode(sha256(body).digest()).decode(),
            "IfNoneMatch": "*"})
        for status in (409, 412):
            self.client.error = ServiceError(status)
            self.assertEqual(self.remote.put("pieces/abc", len(body), digest, BytesIO(body)), {"created": False})
        for code in ("NoSuchKey", "NoSuchBucket"):
            self.client.error = ServiceError(404, code)
            self.assert_status("transport_error",
                               lambda: self.remote.put("pieces/abc", len(body), digest, BytesIO(body)))
        self.client.error = None
        count = len(self.client.calls)
        self.assert_status("integrity_error", lambda: self.remote.put("pieces/abc", len(body), "0" * 64, BytesIO(body)))
        self.assert_status("integrity_error", lambda: self.remote.put("pieces/abc", len(body), digest, BytesIO(body[:-1])))
        self.assertEqual(len(self.client.calls), count)

    def test_cas_expectation_and_definite_vs_unknown(self):
        for expected in (None, '"old-version"'):
            self.assertEqual(self.remote.put("metadata.json", 2, None, BytesIO(b"{}"), expected, True), {"published": True})
            call = self.client.calls[-1][1]
            self.assertEqual({key: value for key, value in call.items() if key in ("IfMatch", "IfNoneMatch")},
                             {"IfNoneMatch": "*"} if expected is None else {"IfMatch": expected})
        for status in (409, 412):
            self.client.error = ServiceError(status)
            self.assertEqual(self.remote.put("metadata.json", 2, None, BytesIO(b"{}"), metadata=True), {"published": False})
        self.client.error = ServiceError(404, "NoSuchKey")
        self.assertEqual(self.remote.put("metadata.json", 2, None, BytesIO(b"{}"), '"old-version"', True), {"published": False})
        for expected, error, status in (
            (None, ServiceError(403), "write_rejected"),
            (None, ServiceError(404, "NoSuchKey"), "write_rejected"),
            (None, ServiceError(404, "NoSuchBucket"), "write_rejected"),
            ('"old-version"', ServiceError(404, "NoSuchBucket"), "write_rejected"),
            ('"old-version"', ServiceError(404, "Other"), "write_rejected"),
            ('"old-version"', ServiceError(404, "NoSuchKey", retries=1), "outcome_unknown"),
            (None, ServiceError(500), "outcome_unknown"),
            (None, ServiceError(412, retries=1), "outcome_unknown"),
            (None, ConnectionResetError(), "outcome_unknown"),
        ):
            self.client.error = error
            before = len(self.client.calls)
            self.assert_status(status, lambda: self.remote.put("metadata.json", 2, None, BytesIO(b"{}"), expected, True))
            self.assertEqual(len(self.client.calls), before + 1)

    def test_get_streaming_exact_bytes_metadata_etag(self):
        data = b"payload" * 20000
        self.client.objects["test/project/pieces/a"] = data
        output = BytesIO()
        self.assertIsNone(self.remote.get("pieces/a", output))
        header, body = output.getvalue().split(b"\n", 1)
        self.assertEqual(json.loads(header), {"ok": {"size": len(data), "sha256": sha256(data).hexdigest()}})
        self.assertEqual(body, data)
        self.client.objects["test/project/metadata.json"] = b"{}"
        output = BytesIO()
        self.remote.get("metadata.json", output, metadata=True)
        header, body = output.getvalue().split(b"\n", 1)
        self.assertEqual(json.loads(header), {"ok": {"exists": True, "etag": '"opaque-etag"', "size": 2}})
        self.assertEqual(body, b"{}")
        self.assertEqual(self.remote.get("missing", BytesIO(), metadata=True), {"exists": False})
        self.assert_status("not_found", lambda: self.remote.get("missing", BytesIO()))

    def test_get_truncated_ranged_or_trailing_body_never_success(self):
        for body, size, extra in ((b"short", 6, {}), (b"long", 3, {}), (b"abc", 3, {"ContentRange": "bytes 0-2/3"})):
            self.client.response = {"Body": BoundedBody(body), "ContentLength": size,
                "ResponseMetadata": {"HTTPStatusCode": 200}, **extra}
            output = BytesIO()
            self.assert_status("integrity_error", lambda: self.remote.get("pieces/a", output))
            self.assertEqual(output.getvalue(), b"")
            self.assertTrue(self.client.response["Body"].closed)

    def test_path_and_target_safety(self):
        for key in ("/absolute", "../escape", "a//b", "s3://evil", "a/..", "a/./b", "a?b"):
            self.assert_status("invalid_argument", lambda: self.remote.key(key))
        for change in ({"bucket": "192.168.0.1"}, {"bucket": "a--x-s3"}, {"prefix": "../bad"},
                       {"region": "us-east-1;command"}, {"prefix": "/root"}):
            self.assert_status("invalid_argument", lambda: app.validate_target({**TARGET, **change}))

    def test_framing_handshake_raw_bytes_and_close(self):
        data = b"{\nnot-json\x00}"
        requests = [app.encoded({"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                    "target": TARGET, "runtime_options": {}}) + b"\n",
                    app.encoded({"op": "put_immutable", "key": "pieces/a", "size": len(data),
                    "sha256": sha256(data).hexdigest()}) + b"\n" + data,
                    app.encoded({"op": "get", "key": "pieces/a"}) + b"\n",
                    b'{"op":"close"}\n']
        output = BytesIO()
        self.assertEqual(app.serve(BytesIO(b"".join(requests)), output, lambda region: self.client), 0)
        stream = BytesIO(output.getvalue())
        self.assertEqual(json.loads(stream.readline())["ok"]["mode"], "cas-store")
        self.assertEqual(json.loads(stream.readline()), {"ok": {"created": True}})
        self.assertEqual(json.loads(stream.readline()), {"ok": {"size": len(data), "sha256": sha256(data).hexdigest()}})
        self.assertEqual(stream.read(len(data)), data)
        self.assertEqual(json.loads(stream.readline()), {"ok": None})
        self.assertEqual(stream.read(), b"")
        self.assertEqual(self.client.closed, 1)

    def test_metadata_framing_cas_upload_and_raw_get(self):
        data = b'{"heads":{}}'
        handshake = {"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                     "target": TARGET, "runtime_options": {}}
        requests = (app.encoded(handshake) + b"\n" + b'{"op":"get_metadata"}\n'
                    + app.encoded({"op": "cas_metadata", "expected_etag": None, "size": len(data)}) + b"\n" + data
                    + b'{"op":"get_metadata"}\n' + b'{"op":"close"}\n')
        output = BytesIO()
        self.assertEqual(app.serve(BytesIO(requests), output, lambda region: self.client), 0)
        stream = BytesIO(output.getvalue())
        stream.readline()
        self.assertEqual(json.loads(stream.readline()), {"ok": {"exists": False}})
        self.assertEqual(json.loads(stream.readline()), {"ok": {"published": True}})
        self.assertEqual(json.loads(stream.readline()), {"ok": {
            "exists": True, "size": len(data), "etag": '"opaque-etag"'}})
        self.assertEqual(stream.read(len(data)), data)
        self.assertEqual(json.loads(stream.readline()), {"ok": None})
        self.assertEqual(stream.read(), b"")

    def test_bad_handshake_and_canonical_bounded_json(self):
        for data in (b'{"op":"head","key":"pieces/a"}\n', b'{"op":"capabilities","op":"close"}\n',
                     b'{ "op":"close"}\n', b'{"op":"close","noise":"' + b"x" * 4096 + b'"}\n',
                     b'{"op":"close","n":NaN}\n'):
            output = BytesIO()
            self.assertEqual(app.serve(BytesIO(data + b'{"op":"close"}\n'), output, lambda r: self.client), 0)
            self.assertIn("error", json.loads(output.getvalue().splitlines()[0]))
        self.assertEqual(self.client.calls, [])

    def test_sdk_setup_retries_redirects_and_configured_endpoint_override(self):
        captured = {}
        class Config:
            def __init__(self, **kwargs):
                captured.update(kwargs)
        events = SimpleNamespace(register_first=lambda event, handler: captured.update(event=event, handler=handler))
        service = SimpleNamespace(operation_model=lambda name: SimpleNamespace(input_shape=SimpleNamespace(members={
            "IfMatch", "IfNoneMatch", "ChecksumSHA256", "ChecksumMode"})))
        client = SimpleNamespace(meta=SimpleNamespace(events=events, service_model=service))
        boto = SimpleNamespace(client=lambda name, **kwargs: captured.update(service=name, **kwargs) or client)
        with patch.dict(sys.modules, {"boto3": boto, "botocore.config": SimpleNamespace(Config=Config)}):
            self.assertIs(app.aws_client(TARGET["region"]), client)
        self.assertEqual(captured["retries"], {"mode": "standard", "total_max_attempts": 1})
        self.assertTrue(captured["ignore_configured_endpoint_urls"])
        self.assertEqual(captured["max_pool_connections"], 32)
        self.assertEqual(captured["event"], "needs-retry.s3")
        for status in (301, 302, 307, 308):
            self.assert_status("transport_error", lambda: captured["handler"]((SimpleNamespace(status_code=status), {})))


if __name__ == "__main__":
    unittest.main()
