"""Test-only S3 fixture bridge for incremental-sync Quint observations.

All repository validation lives in the installed ObjectStoreEndpoint. This
client-based bridge is not packaged; production S3 uses dml-remote-s3.
"""

from base64 import b64encode
from contextlib import closing
import hashlib

from daggerml._object_store import ObjectStoreEndpoint, METADATA_MAX
from daggerml._sync_files import SyncError, copy_bytes, encoded, require


def _field(response, section, key):
    value = response.get(section) if isinstance(response, dict) else None
    return value.get(key) if isinstance(value, dict) else None


def _error(error, stage, publication=False):
    response = getattr(error, "response", {})
    uncertain = "outcome_unknown" if publication else "transport_error"
    if _field(response, "ResponseMetadata", "RetryAttempts") not in (None, 0):
        return SyncError(uncertain, stage)
    if _field(response, "ResponseMetadata", "HTTPStatusCode") in (400, 401, 403, 404, 405, 411, 413, 422):
        return SyncError("write_rejected" if publication else "transport_error", stage)
    return SyncError(uncertain, stage)


class _S3Store:
    batch_max = 256

    def __init__(self, bucket, prefix, region, client):
        self.bucket, self.prefix, self.region, self.client = bucket, prefix, region, client
        self.identity = hashlib.sha256(encoded({"backend": "s3", "bucket": bucket,
                                               "prefix": prefix, "region": region})).hexdigest()
        if hasattr(client, "meta"):
            head = client.meta.service_model.operation_model("HeadObject")
            require("ChecksumMode" in head.input_shape.members, "S3 checksum capability", "unsupported_profile")

    def head(self, key):
        try:
            response = self.client.head_object(Bucket=self.bucket, Key=self.prefix + "/" + key, ChecksumMode="ENABLED")
        except Exception as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(failure, "Error", "Code") in ("NoSuchKey", "404")):
                return None
            raise SyncError("transport_error", "S3 HEAD") from error
        length = response.get("ContentLength")
        checksum = response.get("ChecksumSHA256")
        require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                and response.get("ChecksumType") in (None, "FULL_OBJECT")
                and isinstance(checksum, str), "S3 checksum")
        from base64 import b64decode
        try:
            digest = b64decode(checksum, validate=True)
        except ValueError as error:
            raise SyncError("integrity_error", "S3 checksum") from error
        require(len(digest) == 32, "S3 checksum")
        return {"size": length, "sha256": digest.hex()}

    def head_batch(self, keys):
        return [self.head(key) for key in keys]

    def get(self, key, stream, limit, *, range=None):
        try:
            response = self.client.get_object(Bucket=self.bucket, Key=self.prefix + "/" + key,
                **({"Range": f"bytes={range[0]}-{range[1]}"} if range is not None else {}))
        except Exception as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(failure, "Error", "Code") == "NoSuchKey"):
                raise SyncError("not_found", "S3 GET") from error
            raise SyncError("transport_error", "S3 GET") from error
        body = response.get("Body")
        require(body is not None, "S3 body")
        try:
            with closing(body):
                length = response.get("ContentLength")
                require(_field(response, "ResponseMetadata", "HTTPStatusCode") == (206 if range is not None else 200)
                        and type(length) is int and 0 < length <= limit, "S3 length")
                if range is None:
                    require("ContentRange" not in response, "unexpected S3 ContentRange")
                else:
                    import re
                    match = re.fullmatch(r"bytes (\d+)-(\d+)/(\d+)", response.get("ContentRange", ""))
                    require(match is not None and tuple(map(int, match.groups()[:2])) == tuple(range)
                            and range[1] < int(match.group(3)) <= (1 << 31)
                            and length == range[1]-range[0]+1, "S3 ContentRange")
                actual = hashlib.sha256()
                copy_bytes(body, stream, length, actual)
                require(not body.read(1), "S3 extra body")
                return {"size": length, "sha256": actual.hexdigest()}
        except SyncError:
            raise
        except Exception as error:
            raise SyncError("read_error", "S3 streaming body") from error

    def put_immutable(self, key, size, digest, stream):
        try:
            response = self.client.put_object(
                Bucket=self.bucket, Key=self.prefix + "/" + key, Body=stream, ContentLength=size,
                ChecksumSHA256=b64encode(bytes.fromhex(digest)).decode("ascii"), IfNoneMatch="*")
        except (Exception, KeyboardInterrupt) as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") in (409, 412)
                    and _field(failure, "ResponseMetadata", "RetryAttempts") in (None, 0)):
                return False
            raise _error(error, "S3 staging upload", publication=True) from error
        require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                and _field(response, "ResponseMetadata", "RetryAttempts") in (None, 0),
                "S3 staging upload", "transport_error")
        return True

    def get_metadata(self):
        try:
            response = self.client.get_object(Bucket=self.bucket, Key=self.prefix + "/metadata.json")
        except Exception as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(failure, "Error", "Code") == "NoSuchKey"):
                return None, None
            raise SyncError("transport_error", "metadata read") from error
        body = response.get("Body")
        require(body is not None, "metadata body")
        try:
            with closing(body):
                size = response.get("ContentLength")
                require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                        and "ContentRange" not in response and type(size) is int and size >= 0, "metadata length")
                require(size <= METADATA_MAX, "metadata length", "invalid_bounds")
                data = body.read(size + 1)
                require(isinstance(data, bytes) and len(data) == size, "metadata body")
        except SyncError:
            raise
        except Exception as error:
            raise SyncError("read_error", "metadata read") from error
        return response.get("ETag"), data

    def cas_metadata(self, etag, data):
        condition = {"IfNoneMatch": "*"} if etag is None else {"IfMatch": etag}
        try:
            response = self.client.put_object(Bucket=self.bucket, Key=self.prefix + "/metadata.json", Body=data,
                                             ChecksumSHA256=b64encode(hashlib.sha256(data).digest()).decode("ascii"),
                                             **condition)
        except (Exception, KeyboardInterrupt) as error:
            failure = getattr(error, "response", {})
            if _field(failure, "ResponseMetadata", "RetryAttempts") not in (None, 0):
                raise SyncError("outcome_unknown", "metadata publication") from error
            status = _field(failure, "ResponseMetadata", "HTTPStatusCode")
            if status in (409, 412):
                return False
            if status == 404 and etag is not None:
                raise SyncError("integrity_error", "metadata publication") from error
            raise _error(error, "metadata publication", publication=True) from error
        require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                and _field(response, "ResponseMetadata", "RetryAttempts") in (None, 0),
                "metadata publication", "outcome_unknown")
        return True


class S3Endpoint(ObjectStoreEndpoint):
    def __init__(self, bucket, prefix, region, map_size, cache=None, _client=None, pack_cache=None):
        from daggerml._incremental_sync import validate_target
        target = validate_target({"backend": "s3", "bucket": bucket, "prefix": prefix, "region": region})
        require(_client is not None, "test fixture client", "invalid_argument")
        client = _client
        super().__init__(_S3Store(bucket, prefix, region, client), target, map_size, cache, pack_cache)
        self.bucket, self.prefix, self.client = bucket, prefix, client
