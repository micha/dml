"""Conditional object-store fixture, with no credential or network dependencies."""

from base64 import b64encode
from hashlib import sha256
from io import BytesIO


BUCKET = "fixture-bucket"
PREFIX = "test/project"
REGION = "us-east-1"
METADATA = f"{PREFIX}/metadata.json"


def blob_key(digest):
    return f"{PREFIX}/bundles/{digest}.dmlb"


def checksum(body):
    return b64encode(sha256(body).digest()).decode("ascii")


class ServiceError(Exception):
    def __init__(self, code, status):
        super().__init__(code)
        self.response = {"Error": {"Code": code}, "ResponseMetadata": {"HTTPStatusCode": status}}


class Store:
    def __init__(self, directory):
        self.directory = directory
        self.directory.mkdir()
        self.etags = {}
        self.revision = 0
        self.requests = []
        self.before_publish = None
        self.publish_fault = None
        self.upload_fault = None
        self.read_faults = {}

    def path(self, key):
        if not (key == METADATA or (key.startswith(f"{PREFIX}/bundles/") and
                len(key.split("/")) == 4 and key.endswith(".dmlb"))):
            raise ValueError(f"unexpected S3 key {key!r}")
        return self.directory / key.rsplit("/", 1)[1]

    def snapshot(self):
        return {file.name: file.read_bytes() for file in self.directory.iterdir()}

    def replace(self, key, body):
        self.path(key).write_bytes(body)
        self.revision += 1
        self.etags[key] = f'"fixture-{self.revision}"'  # Opaque and not a hash of the body.
        return self.etags[key]

    def get_object(self, *, Bucket, Key, **kwargs):
        if Bucket != BUCKET or kwargs:
            raise ValueError(f"unexpected GET: {Bucket!r}, {kwargs!r}")
        self.requests.append("meta_get" if Key == METADATA else "blob_get")
        fault = self.read_faults.get(Key)
        if fault == "denied":
            raise ServiceError("AccessDenied", 403)
        if fault == "generic_404":
            raise ServiceError("404", 404)
        if fault == "missing_bucket":
            raise ServiceError("NoSuchBucket", 404)
        path = self.path(Key)
        if not path.is_file():
            raise ServiceError("NoSuchKey", 404)
        body = path.read_bytes()
        count = len(body)
        if fault == "short":
            body = body[:-1]
        return {"Body": BytesIO(body), "ContentLength": count, "ETag": self.etags[Key],
                "ResponseMetadata": {"HTTPStatusCode": 200}}

    def put_object(self, *, Bucket, Key, Body, ChecksumSHA256, IfMatch=None, IfNoneMatch=None, **kwargs):
        if Bucket != BUCKET or kwargs.keys() - {"ContentType"} or ChecksumSHA256 != checksum(Body):
            raise ValueError(f"unexpected PUT: {Bucket!r}, {kwargs!r} or wrong SHA-256 checksum")
        path = self.path(Key)
        is_metadata = Key == METADATA
        condition = "create" if IfNoneMatch == "*" else "match" if IfMatch is not None else "unconditional"
        self.requests.append(f"{'meta' if is_metadata else 'blob'}_put_{condition}")
        if (IfMatch is None) == (IfNoneMatch is None) or (IfNoneMatch is not None and IfNoneMatch != "*"):
            raise ValueError("PUT must have exactly one valid conditional header")
        if not is_metadata and condition != "create":
            raise ValueError("bundle objects are immutable")
        if is_metadata:
            before, self.before_publish = self.before_publish, None
            if before is not None:
                before()
        if (condition == "create" and path.exists()) or (condition == "match" and (
                not path.exists() or self.etags[Key] != IfMatch)):
            raise ServiceError("PreconditionFailed", 412)
        fault = None
        if is_metadata:
            fault, self.publish_fault = self.publish_fault, None
            if fault == "abort":
                raise ServiceError("InternalError", 500)
            if fault == "conditional_conflict":
                raise ServiceError("ConditionalRequestConflict", 409)
        etag = self.replace(Key, Body)
        if not is_metadata and self.upload_fault:
            self.upload_fault = None
            raise ConnectionResetError("fixture dropped the reply after bundle staging")
        if fault == "lost_ack":
            raise ConnectionResetError("fixture dropped the reply after publication")
        return {"ETag": etag, "ResponseMetadata": {"HTTPStatusCode": 200}}
