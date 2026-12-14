"""Standalone IO-only S3 adapter; deliberately independent of daggerml/libdml."""

from base64 import b64decode, b64encode
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import hashlib
import json
import re
import sys
from tempfile import TemporaryFile

PROTOCOL = "dml-remote-adapter-v1"
OBJECT_MAX = 2 << 30
METADATA_MAX = 1 << 20
BATCH_MAX = 256
# Range support is additive; listing/deletion remain an independent paired grant.
MANDATORY_FEATURES = ("head_batch",)
RANGE_FEATURES = ("get_range",)
GC_FEATURES = ("list_page", "delete_object")
JSON_MAX = 4096
BATCH_JSON_MAX = 64 << 10
LIST_MAX = 128
LIST_JSON_MAX = 1 << 20
CONTINUATION_MAX = 2048
BLOCK = 64 << 10
NAME = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,127}")
DIGEST = re.compile(r"[0-9a-f]{64}")
ETAG = re.compile(r'"[!#-~]+"')


class AdapterError(Exception):
    def __init__(self, status):
        self.status = status
        super().__init__(status)


def require(condition, status="protocol_error"):
    if not condition:
        raise AdapterError(status)


def _json_value(value, depth=0):
    # Independent stdlib codec: no daggerml/libdml dependency. These scalar and
    # depth checks match the shared structured contract, not remote-target keys.
    if isinstance(value, str):
        value.encode("utf-8", errors="strict")
    elif isinstance(value, (dict, list, tuple)):
        require(depth < 64)
        if isinstance(value, dict):
            for key, item in value.items():
                require(isinstance(key, str) and "\0" not in key)
                key.encode("utf-8", errors="strict")
                _json_value(item, depth + 1)
        else:
            for item in value:
                _json_value(item, depth + 1)


def encoded(value):
    _json_value(value)
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def _object(pairs):
    result = dict(pairs)
    require(len(result) == len(pairs))
    return result


def read_message(source):
    line = source.readline(BATCH_JSON_MAX + 2)
    require(line.endswith(b"\n") and len(line) <= BATCH_JSON_MAX + 1)
    try:
        value = json.loads(line[:-1].decode("ascii"), object_pairs_hook=_object,
                           parse_constant=lambda _: (_ for _ in ()).throw(AdapterError("protocol_error")))
        require(isinstance(value, dict) and encoded(value) == line[:-1])
        require(len(line) <= (BATCH_JSON_MAX if value.get("op") == "head_batch" else JSON_MAX) + 1)
    except (ValueError, UnicodeError, RecursionError) as error:
        raise AdapterError("protocol_error") from error
    return value


def write_message(output, value, batch=False, listing=False):
    data = encoded(value)
    require(len(data) <= (LIST_JSON_MAX if listing else BATCH_JSON_MAX if batch else JSON_MAX))
    output.write(data + b"\n")
    output.flush()


def fields(request, *names):
    require(request.keys() == {"op", *names})


def _field(response, section, name):
    value = response.get(section) if isinstance(response, dict) else None
    return value.get(name) if isinstance(value, dict) else None


def _matches(pattern, value):
    return isinstance(value, str) and pattern.fullmatch(value) is not None


def validate_target(target):
    require(isinstance(target, dict) and target.keys() == {"bucket", "prefix", "region"}, "invalid_argument")
    bucket, prefix, region = target["bucket"], target["prefix"], target["region"]
    require(isinstance(bucket, str) and re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", bucket)
            and ".." not in bucket and not re.fullmatch(r"(?:[0-9]+\.){3}[0-9]+", bucket)
            and not bucket.startswith(("xn--", "sthree-", "amzn-s3-demo-"))
            and not bucket.endswith(("-s3alias", "--ol-s3", ".mrap", "--x-s3", "--table-s3"))
            and isinstance(prefix, str) and 1 <= len(prefix) <= 877
            and all(_matches(NAME, part) for part in prefix.split("/"))
            and isinstance(region, str) and re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)+", region), "invalid_argument")
    return target


def checked_size(value, limit):
    require(type(value) is int and 0 < value <= limit, "invalid_bounds")
    return value


def checked_range(value):
    require(isinstance(value, list) and len(value) == 2
            and all(type(item) is int and 0 <= item <= (1 << 64) - 1 for item in value)
            and value[0] <= value[1] and value[1] - value[0] + 1 <= OBJECT_MAX,
            "invalid_bounds")
    return value


@contextmanager
def closed_stream(stream):
    # A failed cleanup must not replace an earlier body/spool validation error.
    try:
        yield stream
    except BaseException as primary:
        try:
            stream.close()
        except Exception as cleanup:
            primary.cleanup_error = cleanup
            if hasattr(primary, "add_note"):
                primary.add_note("stream close failed: " + repr(cleanup))
        raise
    else:
        stream.close()


def checked_etag(value):
    require(_matches(ETAG, value) and len(value) <= 256, "integrity_error")
    return value


def copy_bytes(source, output, size, digest=None):
    remaining = size
    while remaining:
        bound = min(BLOCK, remaining)
        data = source.read(bound)
        require(isinstance(data, bytes) and 0 < len(data) <= bound, "integrity_error")
        if output is not None:
            written = output.write(data)
            require(type(written) is int and written == len(data), "transport_error")
        if digest is not None:
            digest.update(data)
        remaining -= len(data)


def _reject_redirect(response, **_kwargs):
    if response is not None and (response[0].status_code in (301, 302, 307, 308)
            or _field(response[1], "Error", "Code") in (
                "PermanentRedirect", "AuthorizationHeaderMalformed", "IllegalLocationConstraintException")):
        raise AdapterError("transport_error")


def aws_client(region):
    try:
        import boto3
        from botocore.config import Config
        client = boto3.client("s3", region_name=region, config=Config(
            retries={"mode": "standard", "total_max_attempts": 1}, connect_timeout=10, read_timeout=120,
            ignore_configured_endpoint_urls=True, max_pool_connections=32))
        client.meta.events.register_first("needs-retry.s3", _reject_redirect)
        put = client.meta.service_model.operation_model("PutObject")
        head = client.meta.service_model.operation_model("HeadObject")
        require({"IfMatch", "IfNoneMatch", "ChecksumSHA256"}.issubset(put.input_shape.members)
                and "ChecksumMode" in head.input_shape.members, "unsupported_profile")
        return client
    except AdapterError:
        raise
    except Exception as error:
        raise AdapterError("unsupported_profile") from error


def failure(error, publication=False):
    response = getattr(error, "response", {})
    retry = _field(response, "ResponseMetadata", "RetryAttempts")
    status = _field(response, "ResponseMetadata", "HTTPStatusCode")
    # No retries, region redirection, or failed transport can establish a CAS
    # outcome. Only a service's definite, unretried rejection can do that.
    if retry in (None, 0) and status in (400, 401, 403, 404, 405, 411, 413, 422):
        return AdapterError("write_rejected" if publication else "transport_error")
    return AdapterError("outcome_unknown" if publication else "transport_error")


class S3Store:
    def __init__(self, target, runtime_options, client_factory=aws_client):
        self.target = validate_target(target)
        require(isinstance(runtime_options, dict) and runtime_options.keys() <= {"head_workers"}, "invalid_argument")
        self.workers = runtime_options.get("head_workers", 8)
        require(type(self.workers) is int and 1 <= self.workers <= 32, "invalid_argument")
        self.client = client_factory(target["region"])

    def capabilities(self):
        return {"protocol": PROTOCOL, "mode": "cas-store", "checksum": "sha256",
                "identity": hashlib.sha256(encoded({"backend": "s3", **self.target})).hexdigest(),
                "limits": {"object_max": OBJECT_MAX, "metadata_max": METADATA_MAX, "batch_max": BATCH_MAX},
                "features": [*MANDATORY_FEATURES, *RANGE_FEATURES, *GC_FEATURES]}

    def key(self, key):
        # Keys are opaque relative paths, never URLs or filesystem traversal.
        require(isinstance(key, str) and 1 <= len(key) <= 1024
                and all(_matches(NAME, part) for part in key.split("/")), "invalid_argument")
        result = self.target["prefix"] + "/" + key
        require(len(result.encode("utf-8")) <= 1024, "invalid_bounds")
        return result

    def head(self, key):
        key = self.key(key)
        try:
            result = self.client.head_object(Bucket=self.target["bucket"], Key=key, ChecksumMode="ENABLED")
        except Exception as error:
            response = getattr(error, "response", {})
            if (_field(response, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(response, "Error", "Code") in ("NoSuchKey", "404")):
                return {"exists": False}
            raise failure(error) from error
        size = result.get("ContentLength")
        require(_field(result, "ResponseMetadata", "HTTPStatusCode") == 200
                and type(size) is int and 0 < size <= OBJECT_MAX
                and result.get("ChecksumType") in (None, "FULL_OBJECT"), "integrity_error")
        try:
            checksum = b64decode(result.get("ChecksumSHA256", ""), validate=True)
        except (ValueError, TypeError) as error:
            raise AdapterError("integrity_error") from error
        require(len(checksum) == 32, "integrity_error")
        return {"exists": True, "size": size, "sha256": checksum.hex()}

    def head_batch(self, keys):
        require(isinstance(keys, list) and 0 < len(keys) <= BATCH_MAX, "invalid_bounds")
        for key in keys:
            self.key(key)
        with ThreadPoolExecutor(max_workers=self.workers, thread_name_prefix="dml-s3-head") as executor:
            return list(executor.map(self.head, keys))

    @staticmethod
    def continuation(value):
        require(value is None or (isinstance(value, str) and 0 < len(value) <= CONTINUATION_MAX
                and all(0x21 <= ord(ch) <= 0x7e for ch in value)), "invalid_argument")
        return value

    def list_page(self, continuation=None, limit=LIST_MAX):
        self.continuation(continuation)
        require(type(limit) is int and 1 <= limit <= LIST_MAX, "invalid_bounds")
        prefix = self.target["prefix"] + "/"
        options = {"ContinuationToken": continuation} if continuation is not None else {}
        try:
            result = self.client.list_objects_v2(Bucket=self.target["bucket"], Prefix=prefix,
                                                  MaxKeys=limit, **options)
        except Exception as error:
            raise failure(error) from error
        require(isinstance(result, dict)
                and _field(result, "ResponseMetadata", "HTTPStatusCode") == 200
                and _field(result, "ResponseMetadata", "RetryAttempts") in (None, 0)
                and type(result.get("IsTruncated")) is bool
                and not result.get("CommonPrefixes"), "integrity_error")
        contents = result.get("Contents", [])
        require(isinstance(contents, list) and len(contents) <= limit, "integrity_error")
        require(type(result.get("KeyCount")) is int and result["KeyCount"] == len(contents), "integrity_error")
        for name, expected in (("Name", self.target["bucket"]), ("Prefix", prefix), ("MaxKeys", limit)):
            if name in result:
                require(type(result[name]) is type(expected) and result[name] == expected, "integrity_error")
        rows, previous = [], None
        for item in contents:
            require(isinstance(item, dict), "integrity_error")
            key, size = item.get("Key"), item.get("Size")
            require(isinstance(key, str) and key.startswith(prefix) and "\0" not in key
                    and len(key.encode("utf-8")) <= 1024 and len(key) > len(prefix)
                    and type(size) is int and 0 <= size <= (1 << 63) - 1, "integrity_error")
            relative = key[len(prefix):]
            binary = relative.encode("utf-8")
            require(previous is None or previous < binary, "integrity_error")
            previous = binary
            rows.append({"key": relative, "size": size})
        cursor = result.get("NextContinuationToken")
        if result["IsTruncated"]:
            try:
                self.continuation(cursor)
            except AdapterError as error:
                raise AdapterError("integrity_error") from error
            require(cursor is not None and cursor != continuation and bool(rows), "integrity_error")
        else:
            require(cursor is None, "integrity_error")
        return {"objects": rows, "continuation": cursor}

    def delete_object(self, key):
        # IO-only defence in depth: metadata and foreign keys are NEVER deletable.
        require(isinstance(key, str) and re.fullmatch(r"(?:pieces|manifests)/[0-9a-f]{64}", key),
                "invalid_argument")
        absolute = self.key(key)
        try:
            result = self.client.delete_object(Bucket=self.target["bucket"], Key=absolute)
        except (Exception, KeyboardInterrupt) as error:
            raise failure(error, publication=True) from error
        require(_field(result, "ResponseMetadata", "HTTPStatusCode") == 204
                and _field(result, "ResponseMetadata", "RetryAttempts") in (None, 0), "outcome_unknown")
        return None

    def get(self, key, output, metadata=False, byte_range=None):
        key = self.key(key)
        options = {}
        if byte_range is not None:
            require(not metadata)
            start, end = checked_range(byte_range)
            options["Range"] = f"bytes={start}-{end}"
        try:
            result = self.client.get_object(Bucket=self.target["bucket"], Key=key, **options)
        except Exception as error:
            response = getattr(error, "response", {})
            if (_field(response, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(response, "Error", "Code") == "NoSuchKey"):
                if metadata:
                    return {"exists": False}
                raise AdapterError("not_found") from error
            raise failure(error) from error
        body = result.get("Body")
        require(body is not None, "integrity_error")
        try:
            try:
                spool = TemporaryFile()
            except BaseException:
                with closed_stream(body):
                    raise
            # Disk-spool and close the SDK body before announcing any success.
            # Only fixed-size transfer buffers are held in memory.
            with closed_stream(spool):
                with closed_stream(body):
                    size = result.get("ContentLength")
                    require(type(size) is int and 0 < size <= (METADATA_MAX if metadata else OBJECT_MAX),
                            "integrity_error")
                    status = _field(result, "ResponseMetadata", "HTTPStatusCode")
                    if byte_range is None:
                        require(status == 200 and "ContentRange" not in result, "integrity_error")
                    else:
                        content_range = result.get("ContentRange")
                        match = (re.fullmatch(r"bytes (0|[1-9][0-9]{0,9})-(0|[1-9][0-9]{0,9})/([1-9][0-9]{0,9})",
                                             content_range) if isinstance(content_range, str) else None)
                        require(status == 206 and match is not None, "integrity_error")
                        actual_start, actual_end, total = map(int, match.groups())
                        require((actual_start, actual_end) == (start, end)
                                and end < total <= OBJECT_MAX and size == end - start + 1,
                                "integrity_error")
                    digest = hashlib.sha256()
                    copy_bytes(body, spool, size, digest)
                    require(body.read(1) == b"", "integrity_error")
                    header = ({"exists": True, "etag": checked_etag(result.get("ETag")), "size": size}
                              if metadata else {"size": size, "sha256": digest.hexdigest()})
                spool.flush()
                spool.seek(0)
                write_message(output, {"ok": header})
                copy_bytes(spool, output, size)
                output.flush()
                return None
        except AdapterError:
            raise
        except Exception as error:
            raise AdapterError("transport_error") from error

    def put(self, key, size, digest, source, expected=None, metadata=False):
        key = self.key(key)
        checked_size(size, METADATA_MAX if metadata else OBJECT_MAX)
        if metadata:
            if expected is not None:
                checked_etag(expected)
        else:
            require(_matches(DIGEST, digest), "invalid_argument")
        with TemporaryFile() as spool:
            actual = hashlib.sha256()
            copy_bytes(source, spool, size, actual)
            require(metadata or actual.hexdigest() == digest, "integrity_error")
            spool.seek(0)
            condition = {"IfMatch": expected} if metadata and expected is not None else {"IfNoneMatch": "*"}
            try:
                response = self.client.put_object(
                    Bucket=self.target["bucket"], Key=key, Body=spool, ContentLength=size,
                    ChecksumSHA256=b64encode(actual.digest()).decode("ascii"), **condition)
            except (Exception, KeyboardInterrupt) as error:
                response = getattr(error, "response", {})
                status = _field(response, "ResponseMetadata", "HTTPStatusCode")
                retries = _field(response, "ResponseMetadata", "RetryAttempts")
                # AWS S3 returns 404 NoSuchKey (not 412) when PutObject with
                # If-Match targets an absent key; never conflate NoSuchBucket
                # or IfNoneMatch 404s with a conditional conflict.
                if retries in (None, 0) and (
                    status in (409, 412)
                    or (metadata and expected is not None and status == 404
                        and _field(response, "Error", "Code") == "NoSuchKey")
                ):
                    return {"published": False} if metadata else {"created": False}
                raise failure(error, metadata) from error
            require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                    and _field(response, "ResponseMetadata", "RetryAttempts") in (None, 0),
                    "outcome_unknown" if metadata else "transport_error")
            return {"published": True} if metadata else {"created": True}

    def close(self):
        close = getattr(self.client, "close", None)
        if close is not None:
            close()


def serve(source, output, client_factory=aws_client):
    remote = None
    try:
        while True:
            try:
                request = read_message(source)
                operation = request.get("op")
                if remote is None:
                    fields(request, "protocol", "backend", "target", "runtime_options")
                    require(operation == "capabilities" and request["protocol"] == PROTOCOL
                            and request["backend"] == "s3", "unsupported_profile")
                    remote = S3Store(request["target"], request["runtime_options"], client_factory)
                    result = remote.capabilities()
                elif operation == "close":
                    fields(request)
                    remote.close()
                    remote = None
                    write_message(output, {"ok": None})
                    return 0
                elif operation == "head":
                    fields(request, "key")
                    result = remote.head(request["key"])
                elif operation == "head_batch":
                    fields(request, "keys")
                    result = remote.head_batch(request["keys"])
                elif operation == "list_page":
                    fields(request, "continuation", "limit")
                    result = remote.list_page(request["continuation"], request["limit"])
                elif operation == "delete_object":
                    fields(request, "key")
                    result = remote.delete_object(request["key"])
                elif operation in ("get", "get_metadata"):
                    if operation == "get":
                        fields(request, "key", *(("range",) if "range" in request else ()))
                        byte_range = checked_range(request["range"]) if "range" in request else None
                    else:
                        fields(request)
                        byte_range = None
                    result = remote.get(request["key"] if operation == "get" else "metadata.json", output,
                                        metadata=operation == "get_metadata", byte_range=byte_range)
                    if result is None:
                        continue
                elif operation == "put_immutable":
                    fields(request, "key", "size", "sha256")
                    result = remote.put(request["key"], request["size"], request["sha256"], source)
                elif operation == "cas_metadata":
                    fields(request, "expected_etag", "size")
                    result = remote.put("metadata.json", request["size"], None, source,
                                        expected=request["expected_etag"], metadata=True)
                else:
                    raise AdapterError("protocol_error")
                write_message(output, {"ok": result}, batch=operation == "head_batch",
                              listing=operation == "list_page")
            except AdapterError as error:
                write_message(output, {"error": error.status})
                # After an error only a clean close is meaningful; this also
                # prevents unread rejected payload bytes becoming new commands.
                try:
                    request = read_message(source)
                    require(request == {"op": "close"})
                    if remote is not None:
                        remote.close()
                        remote = None
                    write_message(output, {"ok": None})
                    return 0
                except AdapterError:
                    return 1
    finally:
        if remote is not None:
            remote.close()


def main():
    if len(sys.argv) != 1:
        return 2
    try:
        return serve(sys.stdin.buffer, sys.stdout.buffer)
    except (OSError, ValueError, KeyboardInterrupt):
        return 1


if __name__ == "__main__":
    sys.exit(main())
