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
        total, extra, status = len(data), {}, 200
        if "Range" in kwargs:
            start, end = map(int, kwargs["Range"].removeprefix("bytes=").split("-"))
            data = data[start:end + 1]
            extra, status = {"ContentRange": f"bytes {start}-{end}/{total}"}, 206
        return {"ContentLength": len(data), "Body": BoundedBody(data), "ETag": '"opaque-etag"',
                "ResponseMetadata": {"HTTPStatusCode": status}, **extra}

    def list_objects_v2(self, **kwargs):
        self.calls.append(("list", kwargs))
        if self.error:
            raise self.error
        if self.response is not None:
            return self.response
        keys = sorted(key for key in self.objects if key.startswith(kwargs["Prefix"]))
        start = int(kwargs.get("ContinuationToken", "0"))
        end = start + kwargs["MaxKeys"]
        return {"Contents": [{"Key": key, "Size": len(self.objects[key])} for key in keys[start:end]],
                "IsTruncated": end < len(keys), "KeyCount": len(keys[start:end]),
                **({"NextContinuationToken": str(end)} if end < len(keys) else {}),
                "ResponseMetadata": {"HTTPStatusCode": 200, "RetryAttempts": 0}}

    def delete_object(self, **kwargs):
        self.calls.append(("delete", kwargs))
        if self.error:
            raise self.error
        self.objects.pop(kwargs["Key"], None)
        return self.response or {"ResponseMetadata": {"HTTPStatusCode": 204, "RetryAttempts": 0}}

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
        caps = self.remote.capabilities()
        self.assertEqual(set(caps), {"protocol", "mode", "identity", "checksum", "limits", "features"})
        self.assertEqual((caps["protocol"], caps["mode"], caps["checksum"]),
                         ("dml-remote-adapter-v1", "cas-store", "sha256"))
        self.assertEqual(caps["features"], ["head_batch", "get_range", "list_page", "delete_object"])
        self.assertEqual(caps["limits"], {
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

    def test_current_batch_wire_accepts_full_batch_and_rejects_oversize(self):
        key = "pieces/" + "1" * 64
        self.client.objects[TARGET["prefix"] + "/" + key] = b"one"
        handshake = {"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                     "target": TARGET, "runtime_options": {}}
        batch = {"op": "head_batch", "keys": [key] * 256}
        self.assertGreater(len(app.encoded(batch)), 4096)
        requests = [handshake, batch, {"op": "head_batch", "keys": [key] * 257}, {"op": "close"}]
        output = BytesIO()
        self.assertEqual(app.serve(BytesIO(b"".join(app.encoded(row) + b"\n" for row in requests)),
                                   output, lambda region: self.client), 0)
        replies = [json.loads(row) for row in output.getvalue().splitlines()]
        self.assertEqual(replies[1], {"ok": [{"exists": True, "size": 3,
                                           "sha256": sha256(b"one").hexdigest()}] * 256})
        self.assertEqual(replies[2:], [{"error": "invalid_bounds"}, {"ok": None}])
        self.assertEqual([name for name, _ in self.client.calls], ["head"] * 256)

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

    def test_gc_list_prefix_pagination_and_foreign_keys(self):
        for key in ("metadata.json", "pieces/" + "a" * 64, "foreign ?/name", "../foreign"):
            self.client.objects[TARGET["prefix"] + "/" + key] = b"x"
        self.client.objects[TARGET["prefix"] + "-neighbor/keep"] = b"untouched"
        page = self.remote.list_page(limit=2)
        self.assertEqual(page, {"objects": [{"key": "../foreign", "size": 1},
                                          {"key": "foreign ?/name", "size": 1}], "continuation": "2"})
        self.assertEqual(self.client.calls[-1], ("list", {"Bucket": TARGET["bucket"],
                         "Prefix": TARGET["prefix"] + "/", "MaxKeys": 2}))
        self.assertEqual(self.remote.list_page(page["continuation"], 2), {
            "objects": [{"key": "metadata.json", "size": 1}, {"key": "pieces/" + "a" * 64, "size": 1}],
            "continuation": None})
        self.assertEqual(self.client.calls[-1][1]["ContinuationToken"], "2")
        self.assertEqual(set(self.remote.capabilities()["features"]), {"head_batch", "get_range", "list_page", "delete_object"})
        for limit in (0, 129, True):
            self.assert_status("invalid_bounds", lambda: self.remote.list_page(limit=limit))
        for cursor in ("", "a b", "a\n", "x" * 2049, 1):
            self.assert_status("invalid_argument", lambda: self.remote.list_page(cursor))

    def test_gc_list_rejects_truncation_escape_order_duplicates_and_shapes(self):
        base = {"Contents": [{"Key": TARGET["prefix"] + "/metadata.json", "Size": 1}],
                "IsTruncated": False, "KeyCount": 1, "ResponseMetadata": {"HTTPStatusCode": 200}}
        for change in ({"IsTruncated": True}, {"IsTruncated": 1},
                       {"NextContinuationToken": "unexpected"}, {"KeyCount": 2}, {"KeyCount": None},
                       {"Name": "neighbor-bucket"}, {"Prefix": "neighbor/"}, {"MaxKeys": True},
                       {"CommonPrefixes": [{"Prefix": "hidden/"}]},
                       {"Contents": [{"Key": "test/project-neighbor/escape", "Size": 1}]},
                       {"Contents": [{"Key": TARGET["prefix"] + "/bad", "Size": True}]},
                       {"Contents": base["Contents"] * 2},
                       {"Contents": [], "IsTruncated": True, "NextContinuationToken": "next"},
                       {"IsTruncated": True, "NextContinuationToken": "same"},
                       {"IsTruncated": True, "NextContinuationToken": "bad token"}):
            self.client.response = {**base, **change}
            if "Contents" in change and "KeyCount" not in change:
                self.client.response["KeyCount"] = len(change["Contents"])
            self.assert_status("integrity_error", lambda: self.remote.list_page("same"))
        self.client.response = {**base, "KeyCount": 2, "Contents": [{"Key": TARGET["prefix"] + "/z", "Size": 1},
                                                   {"Key": TARGET["prefix"] + "/a", "Size": 1}]}
        self.assert_status("integrity_error", lambda: self.remote.list_page())
        self.client.response = None
        self.client.error = ServiceError(403)
        self.assert_status("transport_error", lambda: self.remote.list_page())

    def test_gc_delete_exact_keys_single_call_and_outcomes(self):
        key = "packs/" + "a" * 64
        self.client.objects[TARGET["prefix"] + "/" + key] = b"orphan"
        self.assertIsNone(self.remote.delete_object(key))
        self.assertEqual(self.client.calls[-1], ("delete", {"Bucket": TARGET["bucket"],
                         "Key": TARGET["prefix"] + "/" + key}))
        before = len(self.client.calls)
        for invalid in ("metadata.json", "other/" + "a" * 64, "packs/" + "A" * 64,
                        "packs/" + "a" * 63, "../packs/" + "a" * 64, "/" + key,
                        "pieces/"+"a"*64, "manifests/"+"a"*64):
            self.assert_status("invalid_argument", lambda: self.remote.delete_object(invalid))
        self.assertEqual(len(self.client.calls), before)
        for error, status in ((ServiceError(403), "write_rejected"),
                              (ServiceError(503), "outcome_unknown"),
                              (ServiceError(403, retries=1), "outcome_unknown"),
                              (ConnectionResetError(), "outcome_unknown")):
            self.client.error = error
            before = len(self.client.calls)
            self.assert_status(status, lambda: self.remote.delete_object(key))
            self.assertEqual(len(self.client.calls), before + 1)
        self.client.error = None
        for response in ({"HTTPStatusCode": 200}, {"HTTPStatusCode": 204, "RetryAttempts": 1}):
            self.client.response = {"ResponseMetadata": response}
            self.assert_status("outcome_unknown", lambda: self.remote.delete_object(key))

    def test_gc_framing_listing_and_delete(self):
        key = "packs/" + "b" * 64
        self.client.objects[TARGET["prefix"] + "/" + key] = b"orphan"
        commands = [{"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                     "target": TARGET, "runtime_options": {}},
                    {"op": "list_page", "continuation": None, "limit": 128},
                    {"op": "delete_object", "key": key}, {"op": "close"}]
        output = BytesIO()
        self.assertEqual(app.serve(BytesIO(b"".join(app.encoded(row) + b"\n" for row in commands)),
                                   output, lambda region: self.client), 0)
        replies = [json.loads(row) for row in output.getvalue().splitlines()]
        self.assertEqual(replies[1:], [{"ok": {"objects": [{"key": key, "size": 6}], "continuation": None}},
                                      {"ok": None}, {"ok": None}])
        self.assertEqual([name for name, _ in self.client.calls], ["list", "delete"])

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

    def test_get_range_exact_sdk_request_and_slice_digest(self):
        data = b"range\n\x00payload" * 20000
        self.client.objects["test/project/pieces/a"] = data
        for start, end in ((0, 0), (len(data) - 1, len(data) - 1), (0, len(data) - 1),
                           (app.BLOCK - 1, app.BLOCK * 2 + 3)):
            with self.subTest(start=start, end=end):
                output = BytesIO()
                self.remote.get("pieces/a", output, byte_range=[start, end])
                header, body = output.getvalue().split(b"\n", 1)
                expected = data[start:end + 1]
                self.assertEqual(json.loads(header), {"ok": {
                    "size": len(expected), "sha256": sha256(expected).hexdigest()}})
                self.assertEqual(body, expected)
                self.assertEqual(self.client.calls[-1], ("get", {"Bucket": TARGET["bucket"],
                    "Key": "test/project/pieces/a", "Range": f"bytes={start}-{end}"}))

    def test_get_range_invalid_request_never_calls_sdk(self):
        for value in (True, [], [0], [0, 1, 2], [False, 1], [0, True], [-1, 0],
                      [0, -1], [2, 1], [0, 1 << 64], [1 << 64, 1 << 64],
                      [0, app.OBJECT_MAX], "0-1", [0.0, 1]):
            with self.subTest(value=value):
                self.assert_status("invalid_bounds", lambda: self.remote.get("pieces/a", BytesIO(), byte_range=value))
        self.assert_status("protocol_error", lambda: self.remote.get("metadata.json", BytesIO(), True, [0, 0]))
        self.assertEqual(self.client.calls, [])

    def test_get_range_wire_shapes_and_null_rejection(self):
        self.client.objects["test/project/pieces/a"] = b"abcdef"
        handshake = {"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                     "target": TARGET, "runtime_options": {}}
        get = {"op": "get", "key": "pieces/a", "range": [1, 3]}
        output = BytesIO()
        source = BytesIO(b"".join(app.encoded(row) + b"\n" for row in (handshake, get, {"op": "close"})))
        self.assertEqual(app.serve(source, output, lambda region: self.client), 0)
        stream = BytesIO(output.getvalue())
        stream.readline()
        self.assertEqual(json.loads(stream.readline()), {"ok": {"size": 3, "sha256": sha256(b"bcd").hexdigest()}})
        self.assertEqual(stream.read(3), b"bcd")
        self.assertEqual(json.loads(stream.readline()), {"ok": None})
        for request, status in (({**get, "range": None}, "invalid_bounds"),
                                ({**get, "extra": True}, "protocol_error"),
                                ({"op": "get_metadata", "range": [0, 0]}, "protocol_error")):
            before = len(self.client.calls)
            output = BytesIO()
            source = BytesIO(b"".join(app.encoded(row) + b"\n" for row in (handshake, request, {"op": "close"})))
            self.assertEqual(app.serve(source, output, lambda region: self.client), 0)
            self.assertEqual([json.loads(row) for row in output.getvalue().splitlines()][1:],
                             [{"error": status}, {"ok": None}])
            self.assertEqual(len(self.client.calls), before)

    def test_get_range_response_corruption_never_announces_success(self):
        base = {"ContentLength": 3, "ContentRange": "bytes 1-3/6", "ResponseMetadata": {"HTTPStatusCode": 206}}
        for change in ({"ResponseMetadata": {"HTTPStatusCode": 200}}, {"ContentRange": None},
                       {"ContentRange": "bytes 1-3/*"}, {"ContentRange": "bytes 01-3/6"},
                       {"ContentRange": "bytes 2-3/6"}, {"ContentRange": "bytes 1-4/6"},
                       {"ContentRange": "bytes 1-3/3"}, {"ContentRange": "bytes 1-3/2147483649"},
                       {"ContentLength": 0}, {"ContentLength": True}, {"ContentLength": 4},
                       {"ContentLength": app.OBJECT_MAX + 1},
                       {"ContentRange": "bytes 1-3/" + "9" * 4100}):
            with self.subTest(change=change):
                self.client.response = {**base, **change, "Body": BoundedBody(b"bcd")}
                output = BytesIO()
                self.assert_status("integrity_error", lambda: self.remote.get("pieces/a", output, byte_range=[1, 3]))
                self.assertEqual(output.getvalue(), b"")
                self.assertTrue(self.client.response["Body"].closed)
        for data in (b"bc", b"bcde"):
            self.client.response = {**base, "Body": BoundedBody(data)}
            output = BytesIO()
            self.assert_status("integrity_error", lambda: self.remote.get("pieces/a", output, byte_range=[1, 3]))
            self.assertEqual(output.getvalue(), b"")
        self.client.response = {"ContentLength": 3, "Body": BoundedBody(b"abc"),
                                "ResponseMetadata": {"HTTPStatusCode": 206}}
        self.assert_status("integrity_error", lambda: self.remote.get("pieces/a", BytesIO()))

    def test_get_body_close_and_spool_faults_before_success(self):
        class Body(BoundedBody):
            def __init__(self, fault):
                super().__init__(b"abc")
                self.fault = fault
            def read(self, size=-1):
                if self.fault == "read":
                    raise TimeoutError("SDK read timed out")
                return super().read(size)
            def close(self):
                super().close()
                if self.fault == "close":
                    raise OSError("SDK close failed")
        original_spool = app.TemporaryFile
        class Spool:
            def __init__(self, fault):
                self.file, self.fault = original_spool(), fault
            def __getattr__(self, name):
                return getattr(self.file, name)
            def write(self, data):
                if self.fault == "write":
                    raise OSError("spool write failed")
                if self.fault == "short-write":
                    return self.file.write(data[:1])
                return self.file.write(data)
            def flush(self):
                if self.fault == "flush":
                    raise OSError("spool flush failed")
                return self.file.flush()
            def seek(self, position):
                if self.fault == "seek":
                    raise OSError("spool seek failed")
                return self.file.seek(position)
        for fault in ("read", "close", "open", "write", "short-write", "flush", "seek"):
            with self.subTest(fault=fault):
                body, output = Body(fault), BytesIO()
                self.client.response = {"Body": body, "ContentLength": 3,
                    "ContentRange": "bytes 0-2/3", "ResponseMetadata": {"HTTPStatusCode": 206}}
                def spool():
                    if fault == "open":
                        raise OSError("spool open failed")
                    return Spool(fault)
                with patch.object(app, "TemporaryFile", spool):
                    self.assert_status("transport_error", lambda: self.remote.get("pieces/a", output, byte_range=[0, 2]))
                self.assertEqual(output.getvalue(), b"")
                self.assertTrue(body.closed)
        body = Body("close")
        self.client.response = {"Body": body, "ContentLength": 4,
            "ContentRange": "bytes 0-2/3", "ResponseMetadata": {"HTTPStatusCode": 206}}
        with self.assertRaises(app.AdapterError) as caught:
            self.remote.get("pieces/a", BytesIO(), byte_range=[0, 2])
        self.assertEqual(caught.exception.status, "integrity_error")
        self.assertIsInstance(caught.exception.cleanup_error, OSError)

    def test_get_late_spool_read_and_close_failures_reject_provisional_session(self):
        original = app.TemporaryFile
        class Spool:
            def __init__(self, fault):
                self.file, self.fault = original(), fault
            def __getattr__(self, name):
                return getattr(self.file, name)
            def read(self, size):
                if self.fault == "read":
                    raise OSError("late spool read failed")
                return self.file.read(size)
            def close(self):
                self.file.close()
                if self.fault == "close":
                    raise OSError("late spool close failed")
        self.client.objects["test/project/pieces/a"] = b"abc"
        handshake = {"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                     "target": TARGET, "runtime_options": {}}
        for fault in ("read", "close"):
            with self.subTest(fault=fault):
                output, spools = BytesIO(), []
                source = BytesIO(b"".join(app.encoded(row) + b"\n" for row in (handshake,
                    {"op": "get", "key": "pieces/a", "range": [0, 2]}, {"op": "close"})))
                def spool():
                    result = Spool(fault)
                    spools.append(result)
                    return result
                with patch.object(app, "TemporaryFile", spool):
                    self.assertEqual(app.serve(source, output, lambda region: self.client), 0)
                stream = BytesIO(output.getvalue())
                stream.readline()  # capabilities
                self.assertEqual(json.loads(stream.readline()), {"ok": {"size": 3, "sha256": sha256(b"abc").hexdigest()}})
                if fault == "close":
                    self.assertEqual(stream.read(3), b"abc")
                self.assertEqual(json.loads(stream.readline()), {"error": "transport_error"})
                self.assertEqual(json.loads(stream.readline()), {"ok": None})
                # This error is inside the declared payload (read failure), or
                # unexpected output ahead of close (close failure), never a clean
                # successful GET session at the host's framing boundary.
                self.assertTrue(all(spool.file.closed for spool in spools))

    def test_get_spool_is_disk_backed_and_body_closes_before_header(self):
        data = b"z" * (app.BLOCK * 20 + 7)
        body = BoundedBody(data)
        self.client.response = {"Body": body, "ContentLength": len(data),
            "ContentRange": f"bytes 0-{len(data) - 1}/{len(data)}", "ResponseMetadata": {"HTTPStatusCode": 206}}
        class Output(BytesIO):
            def write(self, value):
                self_test.assertTrue(body.closed)
                return super().write(value)
        self_test, original = self, app.TemporaryFile
        spools = []
        def spool():
            stream = original()
            self.assertGreaterEqual(stream.fileno(), 0)
            spools.append(stream)
            return stream
        output = Output()
        with patch.object(app, "TemporaryFile", spool):
            self.remote.get("pieces/a", output, byte_range=[0, len(data) - 1])
        self.assertEqual(output.getvalue().split(b"\n", 1)[1], data)
        self.assertEqual(len(spools), 1)
        self.assertTrue(spools[0].closed)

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

    def test_current_handshake_requires_all_fields_and_no_repository_declarations(self):
        valid = {"op": "capabilities", "protocol": app.PROTOCOL, "backend": "s3",
                 "target": TARGET, "runtime_options": {}}
        invalid = [{key: value for key, value in valid.items() if key != missing} for missing in valid]
        invalid += [{**valid, "ref_kinds": ["head", "tag"]}, {**valid, "features": ["has_batch"]},
                    {**valid, "protocol": "dml-remote-adapter-v0"}]
        for index, handshake in enumerate(invalid):
            with self.subTest(index=index):
                output = BytesIO()
                self.assertEqual(app.serve(BytesIO(app.encoded(handshake) + b"\n" + b'{"op":"close"}\n'),
                                           output, lambda region: self.client), 0)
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
