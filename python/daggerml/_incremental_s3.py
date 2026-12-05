"""Compatibility S3 endpoint for embedded/mock clients; CLI uses dml-remote-s3.

All repository validation lives in ObjectStoreEndpoint. This private shim keeps
existing client-based consumers working without making boto3 a core dependency.
"""

from base64 import b64encode
from contextlib import closing
import hashlib

from . import s3_transfer as legacy
from ._object_store import ObjectStoreEndpoint, METADATA_MAX
from ._sync_files import MANIFEST_MAX, SyncError, copy_bytes, encoded, require


def _field(response, section, key):
    return legacy._field(response, section, key)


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
        self.helper = legacy.S3Remote(bucket, prefix, region=region, _client=client)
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

    def get(self, key, stream, limit):
        try:
            response = self.client.get_object(Bucket=self.bucket, Key=self.prefix + "/" + key)
        except Exception as error:
            raise SyncError("transport_error", "S3 GET") from error
        body = response.get("Body")
        require(body is not None, "S3 body")
        try:
            with closing(body):
                length = response.get("ContentLength")
                require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                        and "ContentRange" not in response and type(length) is int
                        and 0 < length <= limit, "S3 length")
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
            raise _error(error, "S3 staging upload") from error
        require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                and _field(response, "ResponseMetadata", "RetryAttempts") in (None, 0),
                "S3 staging upload", "transport_error")
        return True

    def get_metadata(self):
        try:
            result = self.helper._get(self.prefix + "/metadata.json", METADATA_MAX, "metadata read")
        except legacy.S3Error as error:
            raise SyncError(error.status, "S3 metadata") from error
        return (None, None) if result is None else (result[1], result[0])

    def cas_metadata(self, etag, data):
        try:
            return self.helper._put(self.prefix + "/metadata.json", data, etag,
                                    "metadata publication", publication=True)
        except legacy.S3Error as error:
            raise SyncError(error.status, "S3 metadata publication") from error


class S3Endpoint(ObjectStoreEndpoint):
    def __init__(self, bucket, prefix, region, map_size, cache=None, _client=None, manifest_cache=None):
        from .incremental_sync import validate_target
        target = validate_target({"backend": "s3", "bucket": bucket, "prefix": prefix, "region": region})
        client = legacy._aws_client(region) if _client is None else _client
        super().__init__(_S3Store(bucket, prefix, region, client), target, map_size, cache, manifest_cache)
        self.bucket, self.prefix, self.client = bucket, prefix, client
