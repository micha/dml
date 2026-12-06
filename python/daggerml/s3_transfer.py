"""Guarded repository transfer directly to an AWS S3 bucket and prefix."""

import argparse
from base64 import b64encode
from contextlib import closing, contextmanager
from dataclasses import dataclass
import hashlib
import json
import re
import sys
from tempfile import TemporaryDirectory

from daggerml import core


_PROFILE = "dml-s3-guarded-dmlb-v1"
_NAME = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,127}")
_ID = re.compile(r"[0-9a-f]{32}")
_SHA256 = re.compile(r"[0-9a-f]{64}")
_ETAG = re.compile(r'"[!#-~]+"')
_BUNDLE_MAX_SIZE = 64 * 1024 * 1024
_METADATA_MAX_SIZE = 1024 * 1024
_INTENT_MAX_SIZE = 4096
# The native map must hold the full encoded bundle plus LMDB page and index
# overhead. This is a transient local capacity bound, not a remote format.
_SCRATCH_MAP_SIZE = 512 * 1024 * 1024


class S3Error(Exception):
    def __init__(self, status, stage):
        self.status = status
        super().__init__(f"{stage}: {status}")


def _matches(pattern, text):
    return isinstance(text, str) and pattern.fullmatch(text) is not None


def _valid_id(value):
    return isinstance(value, bytes) and len(value) == 16


def _guard(ref, expected):
    if not _matches(_NAME, ref) or (expected is not None and not _valid_id(expected)):
        raise S3Error("invalid_argument", "selection")


def _target(bucket, prefix, region):
    if (not isinstance(bucket, str) or not re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", bucket)
            or ".." in bucket or re.fullmatch(r"(?:[0-9]+\.){3}[0-9]+", bucket)
            or bucket.startswith(("xn--", "sthree-", "amzn-s3-demo-"))
            or bucket.endswith(("-s3alias", "--ol-s3", ".mrap", "--x-s3", "--table-s3"))
            or not isinstance(prefix, str) or not 1 <= len(prefix) <= 896
            or not all(_matches(_NAME, part) for part in prefix.split("/"))
            or not isinstance(region, str) or not re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)+", region)):
        raise S3Error("invalid_argument", "bucket/prefix/region")
    return {"bucket": bucket, "prefix": prefix, "region": region}


def _bundle_pointer(bundle):
    if not isinstance(bundle, bytes):
        raise S3Error("invalid_argument", "bundle")
    if not 28 <= len(bundle) <= _BUNDLE_MAX_SIZE:
        raise S3Error("invalid_bounds", "bundle")
    if bundle[:8] != b"DMLB\x01\0\0\0":
        raise S3Error("invalid_header", "bundle")
    return {"root": bundle[8:24].hex(), "sha256": hashlib.sha256(bundle).hexdigest()}


@dataclass(frozen=True)
class PushIntent:
    ref: str
    expected: bytes | None
    root: bytes
    sha256: str
    operation_id: str

    def __post_init__(self):
        _guard(self.ref, self.expected)
        if (not _valid_id(self.root) or not _matches(_SHA256, self.sha256)
                or not _matches(_NAME, self.operation_id)):
            raise S3Error("invalid_argument", "intent")

    @classmethod
    def from_bundle(cls, ref, expected, bundle, operation_id):
        pointer = _bundle_pointer(bundle)
        return cls(ref, expected, bytes.fromhex(pointer["root"]), pointer["sha256"], operation_id)

    def _record(self):
        return {"profile": _PROFILE, "ref": self.ref,
                "expected": self.expected.hex() if self.expected is not None else None,
                "root": self.root.hex(), "sha256": self.sha256}


def _object(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate JSON member")
    return result


def _json(data):
    return json.loads(data.decode("utf-8"), object_pairs_hook=_object)


def _encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")


def _keys(value, *keys):
    return isinstance(value, dict) and value.keys() == set(keys)


def _parse_intent(operation_id, value):
    if (not _keys(value, "profile", "ref", "expected", "root", "sha256") or value["profile"] != _PROFILE
            or not _matches(_ID, value["root"])
            or (value["expected"] is not None and not _matches(_ID, value["expected"]))):
        raise ValueError("malformed intent")
    return PushIntent(value["ref"], None if value["expected"] is None else bytes.fromhex(value["expected"]),
                      bytes.fromhex(value["root"]), value["sha256"], operation_id)


def _metadata(data):
    try:
        value = _json(data)
        if (not _keys(value, "version", "heads", "receipts") or type(value["version"]) is not int
                or value["version"] != 1 or not isinstance(value["heads"], dict)
                or not isinstance(value["receipts"], dict)):
            raise ValueError("incompatible metadata")
        for name, pointer in value["heads"].items():
            if (not _matches(_NAME, name) or not _keys(pointer, "root", "sha256")
                    or not _matches(_ID, pointer["root"]) or not _matches(_SHA256, pointer["sha256"])):
                raise ValueError("malformed head")
        for operation_id, intent in value["receipts"].items():
            _parse_intent(operation_id, intent)
        return value
    except (ValueError, RecursionError, S3Error) as error:
        raise S3Error("integrity_error", "metadata") from error


def _field(response, section, key):
    value = response.get(section) if isinstance(response, dict) else None
    return value.get(key) if isinstance(value, dict) else None


def _reject_redirect(response, **_kwargs):
    # The S3 region redirector is separate from standard SDK retries and can
    # issue a HeadBucket or re-send a request. Require the caller's region.
    if response is not None and (response[0].status_code in (301, 302, 307, 308)
                                 or _field(response[1], "Error", "Code") in (
                                     "PermanentRedirect", "AuthorizationHeaderMalformed",
                                     "IllegalLocationConstraintException")):
        raise S3Error("wrong_region", "S3")


def _aws_client(region):
    try:
        import boto3
        from botocore.config import Config
    except ImportError as error:
        raise S3Error("sdk_unavailable", "S3 SDK (install boto3>=1.35.69,<2)") from error
    try:
        client = boto3.client("s3", region_name=region, config=Config(
            retries={"mode": "standard", "total_max_attempts": 1}, connect_timeout=10, read_timeout=120,
            ignore_configured_endpoint_urls=True))
        put = client.meta.service_model.operation_model("PutObject")
        client.meta.events.register_first("needs-retry.s3", _reject_redirect)
    except Exception as error:
        raise S3Error("client_setup_error", "S3 SDK") from error
    if not {"IfMatch", "IfNoneMatch", "ChecksumSHA256"}.issubset(put.input_shape.members):
        raise S3Error("sdk_incompatible", "S3 SDK (install boto3>=1.35.69,<2)")
    return client


@contextmanager
def _repo(path, stage, *, scratch=False):
    try:
        repo = core.repo_open(path, True, _SCRATCH_MAP_SIZE) if scratch else core.repo_open(path, False)
        try:
            yield repo
        finally:
            core.repo_close(repo)
    except core.Error as error:
        raise S3Error(error.args[0], stage) from error
    except OSError as error:
        raise S3Error("storage_error", stage) from error


def _load_committed(repo, bundle, name, root):
    try:
        imported = core.repo_import_commit_expected(repo, bundle, name, None)
    except core.Error as error:
        status = error.args[0]
        if status not in ("storage_error", "map_full", "out_of_memory"):
            status = "integrity_error"
        raise S3Error(status, "committed bundle") from error
    if imported != root:
        raise S3Error("integrity_error", "committed bundle")


class S3Remote:
    def __init__(self, bucket, prefix, *, region, _client=None):
        _target(bucket, prefix, region)
        self._bucket = bucket
        self._prefix = prefix
        self._metadata_key = prefix + "/metadata.json"
        self._client = _aws_client(region) if _client is None else _client

    def _bundle_key(self, digest):
        return f"{self._prefix}/bundles/{digest}.dmlb"

    def _get(self, key, limit, stage):
        try:
            response = self._client.get_object(Bucket=self._bucket, Key=key)
        except S3Error:
            raise
        except Exception as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(failure, "Error", "Code") == "NoSuchKey"):
                return None
            raise S3Error("transport_error", stage) from error
        body = response.get("Body") if isinstance(response, dict) else None
        if body is None:
            raise S3Error("integrity_error", stage)
        try:
            with closing(body):
                size = response.get("ContentLength")
                if (_field(response, "ResponseMetadata", "HTTPStatusCode") != 200
                        or "ContentRange" in response or type(size) is not int or size < 0):
                    raise S3Error("integrity_error", stage)
                if size > limit:
                    raise S3Error("invalid_bounds", stage)
                data = body.read(size + 1)
                if not isinstance(data, bytes) or len(data) != size:
                    raise S3Error("integrity_error", stage)
        except S3Error:
            raise
        except Exception as error:
            # Includes SDK streaming errors (for example ContentLength truncation).
            raise S3Error("read_error", stage) from error
        return data, response.get("ETag")

    def _put(self, key, data, etag, stage, *, publication=False):
        condition = {"IfNoneMatch": "*"} if etag is None else {"IfMatch": etag}
        checksum = b64encode(hashlib.sha256(data).digest()).decode("ascii")
        uncertain = "outcome_unknown" if publication else "transport_error"
        try:
            response = self._client.put_object(Bucket=self._bucket, Key=key, Body=data,
                                               ChecksumSHA256=checksum, **condition)
        except S3Error:
            raise
        except (Exception, KeyboardInterrupt) as error:
            failure = getattr(error, "response", {})
            if _field(failure, "ResponseMetadata", "RetryAttempts") not in (None, 0):
                raise S3Error(uncertain, stage) from error
            status = _field(failure, "ResponseMetadata", "HTTPStatusCode")
            if status in (409, 412):
                return False
            if status == 404 and publication and etag is not None:
                raise S3Error("integrity_error", stage) from error
            if status in (400, 401, 403, 404, 405, 411, 413, 422):
                raise S3Error("write_rejected", stage) from error
            raise S3Error(uncertain, stage) from error
        if (_field(response, "ResponseMetadata", "HTTPStatusCode") != 200
                or _field(response, "ResponseMetadata", "RetryAttempts") not in (None, 0)):
            raise S3Error(uncertain, stage)
        return True

    def _snapshot(self):
        obj = self._get(self._metadata_key, _METADATA_MAX_SIZE, "metadata read")
        if obj is None:
            return None, {"version": 1, "heads": {}, "receipts": {}}
        data, etag = obj
        # Preserve the complete opaque token, including quotes. Never accept a
        # wildcard or a list in place of a single snapshot entity tag.
        if not _matches(_ETAG, etag) or len(etag) > 256:
            raise S3Error("integrity_error", "metadata ETag")
        return etag, _metadata(data)

    def _blob(self, pointer):
        obj = self._get(self._bundle_key(pointer["sha256"]), _BUNDLE_MAX_SIZE, "bundle read")
        try:
            if obj is not None and _bundle_pointer(obj[0]) == pointer:
                return obj[0]
        except S3Error as error:
            raise S3Error("integrity_error", "bundle") from error
        raise S3Error("integrity_error", "bundle")

    def _selected(self, ref):
        _, state = self._snapshot()
        if ref not in state["heads"]:
            raise S3Error("not_found", "remote head")
        return state["heads"][ref]

    def tip(self, ref):
        _guard(ref, None)
        pointer = self._selected(ref)
        bundle = self._blob(pointer)
        root = bytes.fromhex(pointer["root"])
        with TemporaryDirectory(prefix="dml-s3-") as path, _repo(path, "committed bundle", scratch=True) as repo:
            _load_committed(repo, bundle, b"head", root)
        return root

    def fetch(self, ref, source, repository, remote_label, expected):
        _guard(ref, expected)
        if not _valid_id(source) or not _matches(_NAME, remote_label):
            raise S3Error("invalid_argument", "fetch selection")
        pointer = self._selected(ref)
        if pointer["root"] != source.hex():
            raise S3Error("invalid_state", "fetch source")
        bundle = self._blob(pointer)
        with _repo(repository, "destination") as repo:
            try:
                return core.repo_import_commit_tracking(repo, bundle, remote_label.encode("ascii"),
                                                        ref.encode("ascii"), expected)
            except core.Error as error:
                if error.args[0] in ("invalid_header", "invalid_bounds", "invalid_kind", "invalid_payload", "invalid_utf8"):
                    raise S3Error("integrity_error", "committed bundle") from error
                raise

    @staticmethod
    def _receipt(state, intent):
        actual = state["receipts"].get(intent.operation_id)
        if actual is None:
            return None
        if actual != intent._record():
            raise S3Error("invalid_state", "operation ID collision")
        return intent.root

    def lookup_receipt(self, intent):
        _, state = self._snapshot()
        return self._receipt(state, intent)

    receipt = lookup_receipt  # Original method name.

    def push(self, ref, expected, bundle):
        _guard(ref, expected)
        return self._push(ref, expected, bundle, _bundle_pointer(bundle), None)

    def push_receipt(self, intent, bundle):
        pointer = _bundle_pointer(bundle)
        if pointer != {"root": intent.root.hex(), "sha256": intent.sha256}:
            raise S3Error("invalid_argument", "bundle does not match saved intent")
        return self._push(intent.ref, intent.expected, bundle, pointer, intent)

    @staticmethod
    def _head_expected(state, ref, expected):
        old = state["heads"].get(ref)
        actual = bytes.fromhex(old["root"]) if old is not None else None
        if actual != expected:
            raise S3Error("invalid_state", "remote head guard")
        return old

    def _push(self, ref, expected, bundle, pointer, intent):
        etag, state = self._snapshot()
        if intent is not None and self._receipt(state, intent) is not None:
            return intent.root
        old = self._head_expected(state, ref, expected)
        # Download before opening scratch and finish native validation before
        # any network publication. Import the OLD, independently verified
        # closure first so a new bundle cannot supply missing old data.
        old_bundle = self._blob(old) if old is not None else None
        name = ref.encode("ascii")
        with TemporaryDirectory(prefix="dml-s3-") as path, _repo(path, "push validation", scratch=True) as repo:
            if old is not None:
                _load_committed(repo, old_bundle, name, expected)
            root = core.repo_import_commit_expected(repo, bundle, name, expected)
        if root.hex() != pointer["root"]:
            raise S3Error("integrity_error", "push validation")
        if root == expected and intent is None:
            return root
        if root != expected:
            state["heads"][ref] = pointer
        if intent is not None:
            state["receipts"][intent.operation_id] = intent._record()
        metadata = _encoded(state)
        if len(metadata) > _METADATA_MAX_SIZE:
            raise S3Error("invalid_bounds", "metadata capacity")
        # A lost upload response cannot publish metadata. A conditional miss
        # is fine only if read-back proves the exact blob already exists.
        if old != pointer:
            self._put(self._bundle_key(pointer["sha256"]), bundle, None, "bundle upload")
            self._blob(pointer)
        if self._put(self._metadata_key, metadata, etag, "metadata publication", publication=True):
            return root
        # This write definitely lost the CAS. Reread once without resubmitting
        # it: a different ref might have advanced, or an exact retry won.
        latest_etag, latest = self._snapshot()
        if etag is not None and latest_etag is None:
            raise S3Error("integrity_error", "metadata disappeared")
        if intent is not None and self._receipt(latest, intent) is not None:
            return intent.root
        self._head_expected(latest, ref, expected)
        raise S3Error("conflict", "metadata publication")


def _read_file(path, limit):
    with open(path, "rb") as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise S3Error("invalid_bounds", "input file")
    return data


def _load_intent(path, target):
    try:
        saved = _json(_read_file(path, _INTENT_MAX_SIZE))
        if not _keys(saved, "target", "operation_id", "intent") or saved["target"] != target:
            raise ValueError("invalid intent file or unexpected target")
        return _parse_intent(saved["operation_id"], saved["intent"])
    except (ValueError, RecursionError) as error:
        raise S3Error("invalid_argument", "intent file or target") from error


def _commit_id(text):
    if _ID.fullmatch(text.lower()):
        return bytes.fromhex(text)
    raise argparse.ArgumentTypeError("expected a 32-digit hexadecimal commit ID")


def _expected(text):
    return None if text == "absent" else _commit_id(text)


def _add_source_selection(command):
    selection = command.add_mutually_exclusive_group(required=True)
    selection.add_argument("positional_source_id", metavar="SOURCE_ID", nargs="?", type=_commit_id)
    selection.add_argument("--source-id", metavar="ID", type=_commit_id, help="immutable source commit ID")


def _cli(args):
    target = _target(args.bucket, args.prefix, args.region)
    if args.command in ("prepare", "push", "fetch"):
        source_id = args.source_id if args.source_id is not None else args.positional_source_id
    if args.command in ("prepare", "push"):
        with _repo(args.repository, "source") as repo:
            bundle = core.repo_export_commit(repo, source_id)
    if args.command == "prepare":
        intent = PushIntent.from_bundle(args.ref, args.expected, bundle, args.operation_id)
        saved = _encoded({"target": target, "operation_id": intent.operation_id, "intent": intent._record()})
        with open(args.bundle_file, "xb") as stream:
            stream.write(bundle)
        with open(args.intent_file, "xb") as stream:
            stream.write(saved)
        return intent.root
    if args.command in ("push-receipt", "lookup-receipt"):
        intent = _load_intent(args.intent_file, target)
    remote = S3Remote(**target)
    if args.command == "tip":
        return remote.tip(args.ref)
    if args.command == "fetch":
        return remote.fetch(args.ref, source_id, args.repository, args.remote_label, args.expected)
    if args.command == "push":
        return remote.push(args.ref, args.expected, bundle)
    if args.command == "push-receipt":
        return remote.push_receipt(intent, _read_file(args.bundle_file, _BUNDLE_MAX_SIZE))
    result = remote.lookup_receipt(intent)
    if result is None:
        raise S3Error("not_found", "receipt as of metadata read")
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bucket", required=True, help="AWS general-purpose bucket name")
    parser.add_argument("--prefix", required=True, help="dedicated nonempty repository prefix (no trailing slash)")
    parser.add_argument("--region", required=True, help="bucket's AWS region")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("tip", help="read and validate a remote head").add_argument("ref")
    fetch = commands.add_parser("fetch", help="fetch an explicitly selected tip to a local tracking ref")
    fetch.add_argument("ref")
    _add_source_selection(fetch)
    fetch.add_argument("repository")
    fetch.add_argument("remote_label")
    fetch.add_argument("expected", type=_expected)
    for verb, help_text in (("push", "guarded push without a receipt"), ("prepare", "save an intent and bundle offline")):
        command = commands.add_parser(verb, help=help_text)
        command.add_argument("repository")
        _add_source_selection(command)
        command.add_argument("ref")
        command.add_argument("expected", type=_expected)
        if verb == "prepare":
            command.add_argument("operation_id")
            command.add_argument("intent_file")
            command.add_argument("bundle_file")
    lookup = commands.add_parser("lookup-receipt", aliases=["receipt"],
                                 help="check historical acknowledgment from a saved intent")
    lookup.set_defaults(command="lookup-receipt")
    lookup.add_argument("intent_file")
    receipt_push = commands.add_parser("push-receipt", help="guarded push using an exact saved intent and bundle")
    receipt_push.add_argument("intent_file")
    receipt_push.add_argument("bundle_file")
    args = parser.parse_args(argv)
    try:
        print(_cli(args).hex())
    except (S3Error, OSError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
