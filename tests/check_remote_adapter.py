"""Destructive black-box dml-remote-adapter-v1 conformance (stdlib + daggerml).

Use EMPTY, DISPOSABLE targets. Test heads/receipts are guardedly removed;
CAS GC preserves selected/retained data and explicitly removes disposable
unreachable immutable objects when supported.
Layer A owns independent wire assertions; Layer B uses the installed client/core.
No fixture layout, trace, SDK or cloud credentials are inspected by this runner.
"""
import argparse
from contextlib import contextmanager
from hashlib import sha256
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Timer
import time
import traceback

from process_watchdog import checkpoint

PROTOCOL = "dml-remote-adapter-v1"
JSON_MAX = 4096
BATCH_JSON_MAX = 64 << 10
HEADS_JSON_MAX = 10 << 20
LIST_JSON_MAX = 1 << 20
EMPTY = {"profile": "dml-cas-packed-v1", "packs": {},
         "version": 1, "heads": {}, "tags": {}, "receipts": {}}
BINARY = b'\n\r\x00{"ok":"not a frame"}\n' + bytes(range(128, 256)) + bytes(range(128))
DIGEST = sha256(BINARY).hexdigest()
MISSING = sha256(b"missing conformance object").hexdigest()
STATUS = {"invalid_argument", "invalid_bounds", "invalid_state", "not_found", "integrity_error",
          "unsupported_profile", "protocol_error", "transport_error", "storage_error",
          "outcome_unknown", "write_rejected", "conflict", "read_error", "out_of_memory",
          "map_full", "invalid_encoding", "invalid_type", "invalid_id", "unsupported_version"}


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def pairs(rows):
    value = {}
    for key, item in rows:
        check(key not in value, "duplicate JSON member")
        value[key] = item
    return value


def decode(data):
    return json.loads(data, object_pairs_hook=pairs,
                      parse_constant=lambda value: fail("nonfinite JSON constant"))


def fail(message):
    raise AssertionError(message)


def check(condition, message):
    if not condition:
        fail(message)


def equal(actual, expected, message):
    check(encode(actual) == encode(expected), f"{message}: expected {expected!r}, got {actual!r}")


class Rejection(Exception):
    def __init__(self, status):
        self.status = status
        super().__init__(status)


class Wire:
    """Independent bounded framing, deadline and child lifecycle checker."""
    def __init__(self, runner, target, handshake=True):
        self.runner, self.target, self.closed = runner, target, False
        self.started = time.monotonic()
        self.process = subprocess.Popen([runner.executable], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, env=runner.child_env)
        runner.children.append(self.process)
        self.timed_out = False
        def expire():
            self.timed_out = True
            self.process.kill()
        self.timer = Timer(runner.args.timeout, expire)
        self.timer.daemon = True
        self.timer.start()
        if handshake:
            try:
                self.caps = self.call("capabilities", protocol=PROTOCOL, backend=runner.args.backend,
                                      target=target, runtime_options=runner.options)
                capabilities(self.caps, runner.args.mode)
            except BaseException:
                self.cleanup()
                raise

    def call(self, op, payload=None, **fields):
        frame = encode({"op": op, **fields})
        limit = ((256 << 10) if op in ("publish", "lookup", "publish_batch", "lookup_batch", "select_batch", "recover_select")
                 else BATCH_JSON_MAX if op in ("has_batch", "head_batch") else JSON_MAX)
        check(len(frame) <= limit, "test request exceeds frame bound")
        self.process.stdin.write(frame + b"\n")
        if payload is not None:
            for start in range(0, len(payload), 65536):
                self.process.stdin.write(payload[start:start + 65536])
        self.process.stdin.flush()
        reply_limit = (LIST_JSON_MAX if op == "list_page" else
                       HEADS_JSON_MAX if op in ("list_heads", "list_receipts") else
                       (256 << 10) if op in ("publish_batch", "lookup_batch", "select_batch", "recover_select") else
                       BATCH_JSON_MAX if op in ("has_batch", "head_batch") else JSON_MAX)
        line = self.process.stdout.readline(reply_limit + 2)
        check(line.endswith(b"\n") and len(line) <= reply_limit + 1, "truncated/oversized reply")
        value = decode(line[:-1])
        equal(line[:-1].decode("ascii"), encode(value).decode("ascii"), "noncanonical reply")
        check(isinstance(value, dict), "reply is not an object")
        if value.keys() == {"error"}:
            check(isinstance(value["error"], str) and value["error"] in STATUS,
                  "unknown error status")
            raise Rejection(value["error"])
        check(value.keys() == {"ok"}, "reply envelope fields")
        return value["ok"]

    def payload(self, size):
        check(type(size) is int and 0 <= size <= (1 << 20), "unexpected test payload size")
        data = bytearray()
        while len(data) < size:
            block = self.process.stdout.read(min(65536, size - len(data)))
            check(block, "truncated payload")
            data.extend(block)
        return bytes(data)

    def error(self, status, op, **fields):
        try:
            self.call(op, **fields)
        except Rejection as error:
            check(error.status in ((status,) if isinstance(status, str) else status),
                  f"{op}: expected {status}, got {error.status}")
        else:
            fail(f"{op}: expected framed {status} rejection")

    def close(self):
        try:
            equal(self.call("close"), None, "close reply")
            self.process.stdin.close()
            check(self.process.stdout.read(1) == b"", "stdout noise after close")
            check(self.process.wait() == 0 and not self.timed_out, "nonzero close exit/deadline")
        finally:
            self.cleanup()

    def finish_rejection(self):
        """A rejected handshake permits close, or unpolluted EOF + nonzero exit."""
        try:
            try:
                self.process.stdin.write(encode({"op": "close"}) + b"\n")
                self.process.stdin.flush()
            except BrokenPipeError:
                pass
            line = self.process.stdout.readline(4098)
            if line:
                equal(line.hex(), (encode({"ok": None}) + b"\n").hex(), "rejected-handshake close frame")
                self.process.stdin.close()
                check(self.process.stdout.read(1) == b"", "rejected-handshake stdout noise")
                equal(self.process.wait(), 0, "rejected-handshake close exit")
            else:
                check(self.process.wait() > 0, "handshake rejection EOF must exit cleanly nonzero")
            check(not self.timed_out, "handshake rejection exceeded deadline")
        finally:
            self.cleanup()

    def cleanup(self):
        if self.closed:
            return
        cleanup_started = time.monotonic()
        self.timer.cancel()
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()
        self.timer.join()
        if os.name == "nt":
            # Popen is retained for the reaping audit (and may be retained by a
            # failure traceback). Windows keeps its executable image locked
            # until the waited process HANDLE is released, not merely exited.
            # Close() marks subprocess.Handle closed, so later GC is safe.
            self.process._handle.Close()
        for stream in (self.process.stdin, self.process.stdout):
            try:
                stream.close()
            except OSError:
                pass
        self.closed = True
        self.runner.report["wire_children"].append({
            "pid": self.process.pid, "returncode": self.process.returncode,
            "timed_out": self.timed_out,
            "handle_released": os.name != "nt" or self.process._handle.closed,
            "elapsed_seconds": time.monotonic() - self.started,
            "cleanup_seconds": time.monotonic() - cleanup_started})
        checkpoint("wire.cleaned")

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        if kind:
            self.cleanup()
        else:
            self.close()


def capabilities(value, mode):
    check(isinstance(value, dict), "capabilities object")
    actual = value.get("mode")
    check(actual in ("repository", "cas-store") and mode in ("auto", actual), "capability mode")
    fields = {"protocol", "mode", "identity", "limits", "features"}
    if actual == "cas-store":
        fields.add("checksum")
    else:
        fields.add("ref_kinds")
        equal(value.get("ref_kinds"), ["head", "tag"], "typed repository ref kinds")
    check(value.keys() == fields and value["protocol"] == PROTOCOL, "capability schema/protocol")
    check(isinstance(value["identity"], str) and re.fullmatch(r"(?:(?:posix|windows):)?[0-9a-f]{64}", value["identity"]),
          "capability identity")
    features = value["features"]
    known = {"has_batch", "list_heads", "push_receipts", "head_delete", "tag_delete", "force_push", "receipt_expiry", "atomic_batch", "reachable_recovery", "native_gc", "staging_admin"} if actual == "repository" else {"head_batch", "get_range", "list_page", "delete_object"}
    mandatory = {"has_batch", "list_heads", "push_receipts", "atomic_batch"} if actual == "repository" else {"head_batch"}
    check(isinstance(features, list) and all(isinstance(item, str) for item in features)
          and len(set(features)) == len(features) and mandatory <= set(features) <= known,
          "capability features")
    if actual == "cas-store":
        check(("list_page" in features) == ("delete_object" in features), "paired CAS GC features")
    minima = ({"piece_max": (16 << 20) + 24, "manifest_max": 2 << 30,
               "count_max": 16777216, "total_max": 1 << 40} if actual == "repository" else
              {"object_max": 2 << 30, "metadata_max": 1 << 20})
    limits = value["limits"]
    check(isinstance(limits, dict) and limits.keys() == {*minima, "batch_max"}, "capability limit fields")
    check(all(type(limits[key]) is int and (limits[key] == minimum if actual == "repository" else limits[key] >= minimum)
              for key, minimum in minima.items()), "capability limits")
    check(type(limits["batch_max"]) is int and limits["batch_max"] == 256, "batch_max bound")
    if actual == "cas-store":
        equal(value["checksum"], "sha256", "CAS checksum")


class Runner:
    def __init__(self, args, work, child_env, executable):
        self.args, self.work, self.child_env, self.executable = args, work, child_env, executable
        self.options, self.alt_options = options(args.runtime_option), options(args.alt_runtime_option)
        self.target = object_json(args.target_json)
        self.wire_target = object_json(args.wire_target_json) if args.wire_target_json else self.target
        self.children = []
        self.report = {"ok": False, "mode": None, "checks": [], "limits": {}, "wire_children": [], "workers": [],
                       "destructive": True, "wire_target_separate": args.wire_target_json is not None}

    def case(self, name, function):
        row = {"name": name, "status": "failed"}
        self.report["checks"].append(row)
        started = time.monotonic()
        try:
            function()
            row["status"] = "passed"
            checkpoint("case.completed")
        except BaseException as error:
            row["detail"] = str(error)
            raise
        finally:
            row["elapsed_seconds"] = time.monotonic() - started

    def wire(self):
        return Wire(self, self.wire_target)

    def layer_a(self):
        with self.wire() as wire:
            self.caps = wire.caps
        self.report.update(mode=self.caps["mode"], identity=self.caps["identity"], limits=self.caps["limits"],
                           features=self.caps["features"])
        def stable():
            for runtime in (self.options, self.alt_options or self.options):
                previous, self.options = self.options, runtime
                try:
                    with self.wire() as wire:
                        equal(wire.caps["identity"], self.caps["identity"], "runtime-dependent identity")
                finally:
                    self.options = previous
        self.case("wire.capabilities-and-stable-identity", stable)
        for label, fields in (("wrong-protocol", {"op": "capabilities", "protocol": "dml-remote-adapter-v0",
                                                  "backend": self.args.backend}),
                              ("wrong-backend", {"op": "capabilities", "protocol": PROTOCOL,
                                                 "backend": "conformance-wrong-backend"}),
                              ("non-capabilities-first", {"op": "tip", "ref": "missing"})):
            def negative(fields=fields):
                with_session = Wire(self, self.wire_target, handshake=False)
                try:
                    fields = dict(fields)
                    op = fields.pop("op")
                    if op == "capabilities":
                        fields.update(target=self.wire_target, runtime_options=self.options)
                    with_session.error(("unsupported_profile", "protocol_error", "invalid_argument"), op, **fields)
                    with_session.finish_rejection()
                finally:
                    with_session.cleanup()
            self.case("wire." + label, negative)
        def unknown():
            with self.wire() as wire:
                wire.error("protocol_error", "conformance_unknown")
        self.case("wire.unknown-operation", unknown)
        for key in ("../escape", "/abs"):
            def invalid_key(key=key):
                with self.wire() as wire:
                    if self.caps["mode"] == "cas-store":
                        wire.error(("invalid_argument", "invalid_bounds"), "head", key=key)
                    else:
                        wire.error(("invalid_argument", "invalid_bounds"), "has", kind=key, digest=DIGEST, size=None)
            self.case("wire.invalid-key-" + key, invalid_key)
        if self.caps["mode"] == "cas-store":
            self.cas_wire()
        else:
            self.repo_wire()

    def cas_wire(self):
        key, missing = "packs/" + DIGEST, "packs/" + MISSING
        def absent():
            with self.wire() as wire:
                equal(wire.call("get_metadata"), {"exists": False}, "empty metadata target required")
                equal(wire.call("head", key=key), {"exists": False}, "empty object target required")
                wire.error("not_found", "get", key=missing)
        self.case("wire.cas.absence", absent)
        def read(wire, expected=BINARY):
            digest = sha256(expected).hexdigest()
            equal(wire.call("head", key=key), {"exists": True, "size": len(expected), "sha256": digest}, "head checksum")
            equal(wire.call("get", key=key), {"size": len(expected), "sha256": digest}, "get checksum header")
            equal(wire.payload(len(expected)).hex(), expected.hex(), "binary payload")
        def immutable():
            with self.wire() as wire:
                equal(wire.call("put_immutable", payload=BINARY, key=key, size=len(BINARY), sha256=DIGEST),
                      {"created": True}, "create immutable")
                read(wire)
                for data in (BINARY, b"different valid bytes\n\x00"):
                    equal(wire.call("put_immutable", payload=data, key=key, size=len(data), sha256=sha256(data).hexdigest()),
                          {"created": False}, "immutable existing key")
                    read(wire)
                wire.error("integrity_error", "put_immutable", payload=BINARY, key=missing, size=len(BINARY), sha256=MISSING)
            with self.wire() as wire:
                equal(wire.call("head", key=missing), {"exists": False}, "bad digest did not create")
        self.case("wire.cas.binary-checksum-immutable", immutable)
        if "get_range" in self.caps["features"]:
            def ranges():
                with self.wire() as wire:
                    for start, end in ((0, 0), (len(BINARY) - 1, len(BINARY) - 1), (0, len(BINARY) - 1), (7, 32)):
                        expected = BINARY[start:end + 1]
                        equal(wire.call("get", key=key, range=[start, end]),
                              {"size": len(expected), "sha256": sha256(expected).hexdigest()}, "range slice checksum header")
                        equal(wire.payload(len(expected)).hex(), expected.hex(), "range slice payload")
                    read(wire)  # Ranges must not change full GET or its framing.
                invalid = (None, True, [], [0], [0, 1, 2], [True, 1], [-1, 1],
                           [1, 0], [0, 1 << 64], [0, 2 << 30])
                for bounds in invalid:
                    with self.wire() as wire:
                        wire.error(("invalid_argument", "invalid_bounds", "protocol_error"), "get", key=key, range=bounds)
                with self.wire() as wire:
                    wire.error(("invalid_bounds", "transport_error"), "get", key=key, range=[len(BINARY), len(BINARY)])
                with self.wire() as wire:
                    wire.error("protocol_error", "get_metadata", range=[0, 0])
                with self.wire() as wire:
                    wire.error("protocol_error", "get", key=key, range=[0, 0], unknown=None)
            self.case("wire.cas.get-range", ranges)
        else:
            def absent_range():
                with self.wire() as wire:
                    wire.error("unsupported_profile", "get", key=key, range=[0, 0])
            self.case("wire.cas.get-range-not-advertised", absent_range)
        if "head_batch" in self.caps["features"]:
            def batching():
                with self.wire() as wire:
                    keys = [key, missing, key, missing]
                    expected = [{"exists": True, "size": len(BINARY), "sha256": DIGEST}, {"exists": False}]
                    maximum = self.caps["limits"]["batch_max"]
                    for length in (min(4, maximum), maximum):
                        items = [keys[index % 4] for index in range(length)]
                        equal(wire.call("head_batch", keys=items), [expected[index % 2] for index in range(length)], "head_batch order/length")
                    if len(encode({"op": "head_batch", "keys": [key] * maximum})) <= 4096:
                        self.report["batch_large_frame"] = "not possible at advertised batch_max"
                    else:
                        self.report["batch_large_frame"] = True
                for invalid in ([], [key] * (maximum + 1)):
                    with self.wire() as wire:
                        wire.error("invalid_bounds", "head_batch", keys=invalid)
            self.case("wire.cas.head-batch", batching)
        self.case("wire.cas.metadata-conditional-write", self.metadata)
        if {"list_page", "delete_object"} <= set(self.caps["features"]):
            def gc_io():
                data = b"explicit GC wire orphan"
                orphan = "packs/" + sha256(data).hexdigest()
                with self.wire() as wire:
                    equal(wire.call("put_immutable", payload=data, key=orphan, size=len(data), sha256=sha256(data).hexdigest()),
                          {"created": True}, "GC wire orphan create")
                    cursor, found, cursors = None, [], set()
                    while True:
                        page = wire.call("list_page", continuation=cursor, limit=1)
                        check(isinstance(page, dict) and page.keys() == {"objects", "continuation"}, "listing fields")
                        rows = page["objects"]
                        check(isinstance(rows, list) and len(rows) <= 1, "listing page bound")
                        for row in rows:
                            check(isinstance(row, dict) and row.keys() == {"key", "size"}
                                  and isinstance(row["key"], str) and row["key"]
                                  and type(row["size"]) is int and row["size"] >= 0, "listed object")
                            check(not found or found[-1]["key"].encode("utf-8") < row["key"].encode("utf-8"), "listing order/progress")
                            found.append(row)
                        cursor = page["continuation"]
                        if cursor is None:
                            break
                        check(rows and isinstance(cursor, str) and 0 < len(cursor) <= 2048
                              and all(0x21 <= ord(char) <= 0x7e for char in cursor)
                              and cursor not in cursors, "listing continuation")
                        cursors.add(cursor)
                    check(len(cursors) >= 2, "pagination was not exercised")
                    check({row["key"] for row in found} == {key, orphan, "metadata.json"}, "exact relative namespace")
                    equal(next(row["size"] for row in found if row["key"] == orphan), len(data), "listing exact size")
                    equal(wire.call("delete_object", key=orphan), None, "single deletion acknowledgement")
                    equal(wire.call("head", key=orphan), {"exists": False}, "deleted object absent")
                    equal(wire.call("delete_object", key=orphan), None, "absent deletion is IO idempotent")
                    read(wire)
                for invalid in ("metadata.json", "foreign/" + DIGEST, "packs/" + DIGEST.upper(),
                                "pieces/" + DIGEST, "manifests/" + DIGEST, "../" + key):
                    with self.wire() as wire:
                        wire.error("invalid_argument", "delete_object", key=invalid)
                for limit in (0, 129, True):
                    with self.wire() as wire:
                        wire.error(("invalid_argument", "invalid_bounds"), "list_page", continuation=None, limit=limit)
            self.case("wire.cas.explicit-gc-io", gc_io)

    def metadata(self):
        original, final = encode({"wire": "binary\n\r\u0000"}), encode(EMPTY)
        def read(wire, data):
            header = wire.call("get_metadata")
            check(isinstance(header, dict) and header.keys() == {"exists", "etag", "size"}, "metadata header")
            equal(header["exists"], True, "metadata exists")
            equal(header["size"], len(data), "metadata size")
            etag = header["etag"]
            check(isinstance(etag, str) and 2 <= len(etag) <= 256 and etag[0] == etag[-1] == '"'
                  and all(0x21 <= ord(ch) <= 0x7e and ch != '"' for ch in etag[1:-1]), "metadata ETag")
            equal(wire.payload(len(data)).hex(), data.hex(), "metadata exact bytes")
            return etag
        with self.wire() as wire:
            # This suite's conditional-store profile deliberately requires false
            # for absence + nonnull expectation. The general wire contract also
            # permits definite 4xx write_rejected; report that stricter gap rather
            # than silently treating an external service as fully conformant.
            equal(wire.call("cas_metadata", payload=original, expected_etag='"absent"', size=len(original)),
                  {"published": False}, "absent nonnull expectation")
            equal(wire.call("get_metadata"), {"exists": False}, "failed CAS leaves absence")
            equal(wire.call("cas_metadata", payload=original, expected_etag=None, size=len(original)),
                  {"published": True}, "metadata create")
            etag = read(wire, original)
            for stale in (None, '"wrong-etag"'):
                equal(wire.call("cas_metadata", payload=final, expected_etag=stale, size=len(final)),
                      {"published": False}, "stale metadata expectation")
                equal(read(wire, original), etag, "failed CAS preserves ETag")
            equal(wire.call("cas_metadata", payload=final, expected_etag=etag, size=len(final)),
                  {"published": True}, "matching metadata update")
            read(wire, final)

    def repo_wire(self):
        def absence():
            with self.wire() as wire:
                if "list_heads" in self.caps["features"]:
                    equal(wire.call("list_heads"), {}, "empty repository target required")
                equal(wire.call("has", kind="pieces", digest=MISSING, size=None), False, "absent has")
            for op, fields in (("tip", {"ref": "conformance-absent"}),
                               ("get", {"kind": "pieces", "digest": MISSING, "size": None}),
                               ("select", {"ref": "conformance-absent", "root": "0" * 32})):
                with self.wire() as wire:
                    wire.error("not_found", op, **fields)
            from operation_fixtures import scalar
            intent = scalar("push", {"backend": self.args.backend, **self.wire_target}, "head",
                            "conformance-absent", "0" * 32,
                            {"root": "1" * 32, "stream_sha256": MISSING, "manifest_sha256": MISSING},
                            operation_id="conformance-missing")
            with self.wire() as wire:
                wire.error("not_found", "lookup", intent=intent)
            with self.wire() as wire:
                wire.error("invalid_state", "publish", intent=intent)
        self.case("wire.repository.absence-and-stale-publish", absence)
        def large_current_intent():
            from operation_fixtures import scalar
            intent = scalar("push", {"backend": self.args.backend, **self.wire_target}, "head",
                            "conformance-absent", None,
                            {"root": "1" * 32, "stream_sha256": MISSING, "manifest_sha256": MISSING},
                            operation_id="conformance-large")
            intent["local"] = {"repository": os.path.abspath("local") + "/x" * 2200,
                               "repository_identity": "posix:" + "0" * 64, "remote_name": None, "definition": None,
                               "tracking_expected": [{"kind": "head", "name": "conformance-absent", "expected": None}],
                               "owned_directory": None}
            check(len(encode({"op": "lookup", "intent": intent})) > JSON_MAX,
                  "large current scalar intent fixture must exceed old 4096-byte header")
            with self.wire() as wire:
                wire.error("not_found", "lookup", intent=intent)
        self.case("wire.repository.current-operation-large-intent", large_current_intent)
        for kind in ("head", "tag"):
            if kind + "_delete" not in self.caps["features"]:
                continue
            def guarded_delete(kind=kind):
                with self.wire() as wire:
                    wire.error("not_found", "delete_" + kind, ref="conformance-absent", expected="0" * 32)
                for guard in (None, "absent", "A" * 32, "0" * 31):
                    with self.wire() as wire:
                        wire.error("invalid_argument", "delete_" + kind, ref="conformance-absent", expected=guard)
            self.case("wire.repository.guarded-" + kind + "-delete", guarded_delete)
        def binary():
            with self.wire() as wire:
                equal(wire.call("put", payload=BINARY, kind="pieces", digest=DIGEST, size=len(BINARY)), None, "put")
                for size, expected in ((len(BINARY), True), (None, True), (len(BINARY) + 1, False)):
                    equal(wire.call("has", kind="pieces", digest=DIGEST, size=size), expected, "has exact size")
                equal(wire.call("get", kind="pieces", digest=DIGEST, size=None), {"size": len(BINARY)}, "get size")
                equal(wire.payload(len(BINARY)).hex(), BINARY.hex(), "binary payload")
            for digest in (MISSING, DIGEST):
                with self.wire() as wire:
                    wire.error("integrity_error", "put", payload=b"bad bytes", kind="pieces", digest=digest, size=9)
            with self.wire() as wire:
                equal(wire.call("has", kind="pieces", digest=MISSING, size=None), False, "bad digest absent")
                equal(wire.call("get", kind="pieces", digest=DIGEST, size=None), {"size": len(BINARY)}, "bad digest preserves valid object")
                equal(wire.payload(len(BINARY)).hex(), BINARY.hex(), "preserved object bytes")
        self.case("wire.repository.binary-checksum", binary)
        if "has_batch" in self.caps["features"]:
            def batching():
                rows = [{"digest": DIGEST, "size": len(BINARY)}, {"digest": MISSING, "size": None},
                        {"digest": DIGEST, "size": len(BINARY) + 1}, {"digest": DIGEST, "size": None}]
                maximum = self.caps["limits"]["batch_max"]
                with self.wire() as wire:
                    for length in (min(4, maximum), maximum):
                        items = [rows[index % 4] for index in range(length)]
                        equal(wire.call("has_batch", kind="pieces", items=items),
                              [[True, False, False, True][index % 4] for index in range(length)], "has_batch order/length")
                    self.report["batch_large_frame"] = (True if len(encode({"op": "has_batch", "kind": "pieces", "items": rows * (maximum // 4)})) > 4096
                                                        else "not possible at advertised batch_max")
                for invalid in ([], [rows[0]] * (maximum + 1)):
                    with self.wire() as wire:
                        wire.error("invalid_bounds", "has_batch", kind="pieces", items=invalid)
            self.case("wire.repository.has-batch", batching)

    def worker(self, operation, expected_status="ok", **fields):
        request = {"operation": operation, "backend": self.args.backend, "target": self.target,
                   "runtime_options": self.alt_options or self.options, "timeout": self.args.timeout, **fields}
        started = time.monotonic()
        audit = {"operation": operation, "deadline_seconds": self.args.timeout + 20, "timed_out": False}
        self.report["workers"].append(audit)
        try:
            child = subprocess.run([sys.executable, "-B", str(Path(__file__).absolute()), "--_worker", encode(request).decode()],
                                   env=self.child_env, capture_output=True, timeout=self.args.timeout + 20)
        except subprocess.TimeoutExpired as error:
            audit.update(timed_out=True, stdout_bytes=len(error.output or b""), stderr_bytes=len(error.stderr or b""))
            raise
        finally:
            audit["elapsed_seconds"] = time.monotonic() - started
        audit.update(returncode=child.returncode, stdout_bytes=len(child.stdout), stderr_bytes=len(child.stderr))
        check(child.returncode == 0, "client worker failed: " + child.stderr.decode(errors="replace"))
        result = decode(child.stdout)
        audit.update(reaped=result["reaped"], adapter_children=result["adapter_children"])
        check(result["reaped"], "client adapter children not reaped")
        equal(result["status"], expected_status, f"client {operation} status")
        if operation not in ("gc_inspect", "gc_collect"):
            check(not ({"list_page", "delete_object"} & set(result["operations"])),
                  "routine sync/admin unexpectedly used GC listing/deletion")
        elif operation == "gc_inspect":
            check("delete_object" not in result["operations"], "GC inspection performed deletion")
        if fields.get("no_payload"):
            check(set(result["operations"]) <= {"capabilities", "lookup", "get_metadata", "close"},
                  "historical receipt performed payload/HEAD I/O")
        if fields.get("metadata_only"):
            check(set(result["operations"]) <= {"capabilities", "delete_head", "get_metadata", "cas_metadata", "close"},
                  "head deletion performed payload/HEAD I/O")
            check(result["operations"].count("cas_metadata") <= 1
                  and result["operations"].count("delete_head") <= 1, "head deletion retried mutation")
        if fields.get("no_mutation"):
            check(not ({"delete_head", "delete_object", "cas_metadata", "put", "put_immutable", "publish"} & set(result["operations"])),
                  "unsupported/invalid deletion attempted mutation")
        checkpoint("worker.completed")
        return result.get("value")

    def layer_b(self):
        from daggerml import core, _incremental_sync as app
        from native_stream_helpers import import_expected
        from daggerml._incremental_files import capture
        from daggerml._sync_files import Files, repository
        source, local = self.work / "source", self.work / "local"
        ids, records, streams = seed(source)
        initial = self.work / "initial"
        changed = self.work / "changed"
        later = self.work / "later"
        target = {"backend": self.args.backend, **self.target}
        def configure(handle):
            if self.caps["mode"] != "cas-store":
                return
            txn = core.txn_begin(handle, core.TXN_WRITE)
            try:
                core.txn_remote_create(txn, b"upstream", self.args.backend.encode("ascii"), encode(self.target))
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)
        def state(path, label, expected, operation, ref="review", ref_kind="head"):
            path.mkdir()
            from operation_fixtures import scalar, selection
            if self.caps["mode"] == "cas-store":
                with repository(source, app.MAP_SIZE) as handle:
                    txn = core.txn_begin(handle, core.TXN_READ)
                    try:
                        core.cas_source_validate(txn, (ids[label],))
                    finally:
                        core.txn_abort(txn)
                selected = {"root": ids[label].hex(), "stream_sha256": None, "manifest_sha256": None}
                intent = scalar("push", target, ref_kind, ref, ids[expected].hex() if expected else None,
                                selected, operation_id=operation, repository=source, label=None)
            else:
                manifest = capture(source, ids[label], Files(path / "data"), app.MAP_SIZE, ref_kind=ref_kind)
                intent = scalar("push", target, ref_kind, ref, ids[expected].hex() if expected else None,
                                selection(manifest), operation_id=operation)
            app.save_state(path, intent)
            return intent
        original = state(initial, "base", None, "conformance-initial")
        state(changed, "merge", "base", "conformance-merge")
        state(later, "next", "merge", "conformance-next")
        mirror = self.work / "mirror"
        state(mirror, "base", None, "conformance-mirror", "mirror")
        same = self.work / "same"
        state(same, "merge", "merge", "conformance-same")
        stale = self.work / "stale"
        state(stale, "next", "base", "conformance-stale")
        divergent = self.work / "divergent"
        state(divergent, "divergent", "merge", "conformance-divergent")
        typed = self.caps["mode"] == "cas-store" or self.caps.get("ref_kinds") == ["head", "tag"]
        tag_state, duplicate_tag, collision_tag = (self.work / name for name in ("tag", "duplicate-tag", "collision-tag"))
        if typed:
            state(tag_state, "tag-merge", None, "conformance-tag", ref_kind="tag")
            state(duplicate_tag, "tag-merge", None, "conformance-duplicate-tag", ref_kind="tag")
            state(collision_tag, "tag-merge", None, original["operation_id"], ref_kind="tag")
        with repository(local, app.MAP_SIZE, create=True) as repo:
            import_expected(repo, streams["side"], b"main", None)
            configure(repo)
        def resume(path, status="ok", **extra):
            return self.worker("resume", status, state=str(path), **extra)
        def tip(root):
            equal(self.worker("tip", ref="review"), ids[root].hex(), "remote tip")
        if self.caps["mode"] == "cas-store" and "get_range" not in self.caps["features"]:
            self.case("client.packed-requires-range-before-staging", lambda:
                      self.worker("resume", "unsupported_profile", state=str(initial),
                                  no_payload=True, no_mutation=True))
            return
        def paused_push():
            resume(initial, "paused", piece_budget=0 if self.caps["mode"] == "cas-store" else 1,
                   runtime_options=self.options)
            retired = self.work / "retired-source"
            source.rename(retired)
            if self.caps["mode"] == "cas-store":
                with repository(source, app.MAP_SIZE, create=True):
                    pass
                # A complete saved plan permits absence, never adoption of a
                # different repository now occupying the captured source path.
                resume(initial, "conflict", no_payload=True, no_mutation=True)
                shutil.rmtree(source)
            equal(resume(initial), ids["base"].hex(), "new-process push resume")
            # Packed prepare is source-backed. Only this paused operation has a
            # verified payload plan; later independent states still need source.
            if self.caps["mode"] == "cas-store":
                retired.rename(source)
            tip("base")
        self.case("client.paused-push-after-source-retirement", paused_push)
        if self.caps["mode"] == "cas-store":
            def catalogued_source_loss():
                pending = self.work / "catalog-plan-recovery"
                state(pending, "side", None, "conformance-catalog-recovery", "temporary-recovery")
                resume(pending, "paused", piece_budget=0)
                retired = self.work / "retired-catalog-source"
                source.rename(retired)
                # Exercise cold index install and full saved-plan proof without
                # publishing an extra fixture ref/receipt or moving later faults.
                resume(pending, "paused", piece_budget=0, no_mutation=True)
                retired.rename(source)
            self.case("client.saved-plan-source-loss-with-existing-catalog-default-cache", catalogued_source_loss)
            def historical_source_guards():
                variants = [("missing", None), ("replacement", "conflict")]
                if os.name != "nt":
                    variants.append(("symlink", "integrity_error"))
                    if os.geteuid() != 0:
                        variants.append(("unreadable", "permission_denied"))
                pending = self.work / "catalog-plan-recovery"
                completed = []
                for label, absent_status in variants:
                    retired = self.work / ("historical-source-" + label)
                    original_mode = (source / "data.mdb").stat().st_mode
                    if label == "unreadable":
                        (source / "data.mdb").chmod(0)
                    else:
                        source.rename(retired)
                        if label == "replacement":
                            with repository(source, app.MAP_SIZE, create=True):
                                pass
                        elif label == "symlink":
                            source.symlink_to(retired, target_is_directory=True)
                    try:
                        equal(self.worker("lookup", state=str(initial), no_payload=True, no_mutation=True),
                              ids["base"].hex(), "source-independent historical lookup")
                        equal(resume(initial, no_payload=True, no_mutation=True), ids["base"].hex(),
                              "source-independent historical retry")
                        if absent_status:
                            resume(pending, absent_status, no_payload=True, no_mutation=True)
                        else:
                            resume(pending, "paused", piece_budget=0, no_mutation=True)
                        completed.append(label)
                    finally:
                        if label == "unreadable":
                            (source / "data.mdb").chmod(original_mode)
                        else:
                            if label == "replacement":
                                shutil.rmtree(source)
                            elif label == "symlink":
                                source.unlink()
                            retired.rename(source)
                self.report["historical_source_controls"] = completed
            self.case("client.receipt-before-source-and-absence-only-attachment", historical_source_guards)
        self.case("client.second-head", lambda: equal(resume(mirror), ids["base"].hex(), "mirror push"))
        if typed:
            def tag_sync():
                equal(resume(tag_state), ids["tag-merge"].hex(), "create-only typed tag publication")
                equal(self.worker("tip_tag", ref="review"), ids["tag-merge"].hex(), "equal-name tag selection")
                tip("base")
                resume(duplicate_tag, "invalid_state")
                self.worker("lookup", "invalid_state", state=str(collision_tag), no_payload=True)
                receipt = self.worker("inspect_receipt", operation_id="conformance-tag")
                equal(receipt["updates"][0]["kind"], "tag", "receipt inspection preserves explicit kind")
                equal(receipt["updates"][0]["expected"], None, "tag receipt absent expectation")
                shutil.rmtree(tag_state / "data")
                equal(self.worker("lookup", state=str(tag_state), no_payload=True), ids["tag-merge"].hex(),
                      "payload-free exact typed recovery")
                tag_local = self.work / "tag-local"
                with repository(tag_local, app.MAP_SIZE, create=True) as handle:
                    import_expected(handle, streams["side"], b"main", None)
                    configure(handle)
                equal(self.worker("fetch", state=str(self.work / "tag-fetch"), root=ids["tag-merge"].hex(),
                                  local=str(tag_local), expected=None, ref_kind="tag"), ids["tag-merge"].hex(), "typed tag fetch")
                with repository(tag_local, app.MAP_SIZE) as handle:
                    txn = core.txn_begin(handle, core.TXN_READ)
                    try:
                        equal(core.txn_tracking_tag_get(txn, b"upstream", b"review").hex(), ids["tag-merge"].hex(), "tracking tag")
                        equal(core.txn_tag_list(txn), [], "fetch did not adopt local tags")
                        equal(core.txn_ref_get(txn, b"main").hex(), ids["side"].hex(), "tag fetch preserved local head")
                        for (kind, identifier), (packed, label) in records.items():
                            if label not in ("base", "side", "tag-parent", "tag-merge"):
                                continue
                            actual = (core.txn_get_datum(txn, identifier) if kind == core.REC_DATUM
                                      else core.txn_get_object(txn, kind, identifier))
                            equal(actual.hex(), packed.hex(), "all-parent tag closure readback")
                    finally:
                        core.txn_abort(txn)
                # Pruning releases the receipt only. Subsequent GC must retain
                # this tag-only history, including both parents and every datum.
                self.worker("prune_receipt", operation_id="conformance-tag", token=receipt["token"])
                self.worker("lookup", "not_found", state=str(tag_state), no_payload=True)
            self.case("client.explicit-tag-sync", tag_sync)
        else:
            self.report["checks"].append({"name": "client.explicit-tag-sync", "status": "skipped",
                                           "detail": "repository adapter did not negotiate typed refs"})
        def listing():
            if self.caps["mode"] == "repository" and "list_heads" not in self.caps["features"]:
                self.worker("list_heads", "unsupported_profile")
            else:
                equal(self.worker("list_heads"), {"mirror": ids["base"].hex(), "review": ids["base"].hex()}, "head enumeration")
        self.case("client.ls-remote", listing)
        fetch = self.work / "fetch"
        def fetched():
            before = sha256((local / "data.mdb").read_bytes()).hexdigest()
            self.worker("fetch", "paused", state=str(fetch), root=ids["base"].hex(), local=str(local),
                        expected=None, piece_budget=0 if self.caps["mode"] == "cas-store" else 1,
                        runtime_options=self.options)
            equal(sha256((local / "data.mdb").read_bytes()).hexdigest(), before, "paused fetch leaves native repository unchanged")
            with repository(local, app.MAP_SIZE) as repo:
                txn = core.txn_begin(repo, core.TXN_READ)
                try:
                    equal(core.txn_ref_get(txn, b"main").hex(), ids["side"].hex(), "paused fetch preserves local head")
                    try:
                        core.txn_tracking_ref_get(txn, b"upstream", b"review")
                    except core.Error as error:
                        equal(error.args[0], "not_found", "paused fetch tracking status")
                    else:
                        fail("paused fetch published tracking ref")
                finally:
                    core.txn_abort(txn)
            equal(resume(fetch), ids["base"].hex(), "new-process fetch resume")
            native_readback(local, ids, records, "base", ids["side"])
        self.case("client.paused-fetch-and-independent-native-readback", fetched)
        self.case("client.second-parent-fast-forward", lambda: equal(resume(changed), ids["merge"].hex(), "merge push"))
        def stale_guard():
            resume(stale, "invalid_state")
            tip("merge")
        self.case("client.stale-expected", stale_guard)
        if self.args.opaque_repository:
            check(self.caps["mode"] == "repository", "--opaque-repository requires repository mode")
            self.report["checks"].append({"name": "client.divergent-non-fast-forward", "status": "skipped",
                                           "detail": "explicit --opaque-repository; stub has no native ancestry authority"})
        else:
            def nonff():
                resume(divergent, "invalid_state")
                tip("merge")
            self.case("client.divergent-non-fast-forward", nonff)
        self.case("client.same-tip-new-operation", lambda: equal(resume(same), ids["merge"].hex(), "same-tip receipt"))
        def wrong_root():
            before = sha256((local / "data.mdb").read_bytes()).hexdigest()
            self.worker("fetch", "invalid_state", state=str(self.work / "wrong-fetch"), root=ids["side"].hex(),
                        local=str(local), expected=ids["base"].hex())
            equal(sha256((local / "data.mdb").read_bytes()).hexdigest(), before, "wrong-root local repository unchanged")
            tip("merge")
        self.case("client.wrong-root-fetch", wrong_root)
        def incremental_fetch():
            self.worker("fetch", state=str(self.work / "changed-fetch"), root=ids["merge"].hex(),
                        local=str(local), expected=ids["base"].hex())
            native_readback(local, ids, records, "merge", ids["side"])
            # Local apply has no adapter/network session.
            with repository(local, app.MAP_SIZE) as repo:
                core.repo_apply_tracking(repo, b"upstream", b"review", ids["merge"], b"main", ids["side"])
            native_readback(local, ids, records, "merge", ids["merge"])
        self.case("client.incremental-fetch-and-offline-apply", incremental_fetch)
        self.case("client.advance-head", lambda: equal(resume(later), ids["next"].hex(), "advance"))
        def historical():
            if self.caps["mode"] == "cas-store":
                source.rename(self.work / "retired-source")
            shutil.rmtree(self.work / "retired-source")
            shutil.rmtree(initial / "data")
            equal(self.worker("lookup", state=str(initial), no_payload=True), ids["base"].hex(), "historical lookup without payload")
            collision = self.work / "collision"
            collision.mkdir()
            from operation_fixtures import alter_scalar
            app.save_state(collision, {**alter_scalar(original, root=ids["side"].hex()), "local": None})
            self.worker("lookup", "invalid_state", state=str(collision), no_payload=True)
            unknown = self.work / "unknown"
            unknown.mkdir()
            app.save_state(unknown, {**original, "operation_id": "conformance-unknown", "local": None})
            self.worker("lookup", "not_found", state=str(unknown), no_payload=True)
            equal(resume(initial, no_payload=True), ids["base"].hex(), "historical idempotent resume")
            if self.caps["mode"] == "cas-store" or "push_receipts" in self.caps["features"]:
                rows = self.worker("list_receipts")
                names = [row["operation_id"] for row in rows]
                equal(names, sorted(set(names)), "receipt enumeration order")
                receipt = self.worker("inspect_receipt", operation_id=original["operation_id"])
                equal(receipt["updates"][0]["target"], ids["base"].hex(), "historical inspection target")
                equal(receipt["updates"][0]["name"], "review", "historical inspection ref")
                # Another valid receipt is an exact, syntactically valid mismatch.
                wrong = next(row["token"] for row in rows if row["operation_id"] != original["operation_id"])
                self.worker("prune_receipt", "invalid_state" if self.caps["mode"] == "repository" else "invalid_argument",
                            operation_id=original["operation_id"], token=wrong)
                self.worker("prune_receipt", operation_id=original["operation_id"], token=receipt["token"])
                self.worker("inspect_receipt", "not_found", operation_id=original["operation_id"])
                self.worker("lookup", "not_found", state=str(initial), no_payload=True)
                self.worker("prune_receipt", "not_found", operation_id=original["operation_id"], token=receipt["token"])
                remaining = self.worker("list_receipts")
                equal([row for row in rows if row["operation_id"] != original["operation_id"]], remaining,
                      "receipt pruning preserves neighbors")
            tip("next")
        self.case("client.historical-receipts-collision-and-idempotence", historical)
        if self.caps["mode"] == "cas-store":
            def guarded_gc():
                if not {"list_page", "delete_object"} <= set(self.caps["features"]):
                    self.worker("gc_inspect", "unsupported_profile")
                    return
                receipts = self.worker("list_receipts")
                heads = self.worker("list_heads")
                refs = self.worker("list_refs")
                data = b"unreachable black-box GC object"
                key = "packs/" + sha256(data).hexdigest()
                with Wire(self, self.target) as wire:
                    equal(wire.call("put_immutable", payload=data, key=key, size=len(data), sha256=sha256(data).hexdigest()),
                          {"created": True}, "GC candidate staged")
                report = self.worker("gc_inspect")
                equal(report["profile"], "dml-cas-gc-v1", "GC report profile")
                equal(report["tags"], 1, "tag-only root is counted independently")
                check(report["collectible"] and report["foreign_count"] == 0 and report["foreign_keys"] == []
                      and report["unreachable"]["count"] >= 1 and report["unreachable"]["bytes"] >= len(data)
                      and report["live"]["count"] > 0 and re.fullmatch(r"[0-9a-f]{64}", report["token"]), "GC inventory classification")
                self.worker("gc_collect", "invalid_argument", expected=report["token"], quiescent=False)
                self.worker("gc_collect", "invalid_state", expected="0" * 64, quiescent=True)
                with Wire(self, self.target) as wire:
                    equal(wire.call("head", key=key), {"exists": True, "size": len(data), "sha256": sha256(data).hexdigest()},
                          "rejected collection preserved candidate")
                result = self.worker("gc_collect", expected=report["token"], quiescent=True)
                equal(result["removed"], report["unreachable"]["count"], "GC removed exact inspected count")
                equal(result["removed_bytes"], report["unreachable"]["bytes"], "GC removed exact inspected bytes")
                equal(self.worker("list_receipts"), receipts, "GC preserves exact receipt metadata")
                equal(self.worker("list_heads"), heads, "GC preserves exact head metadata")
                equal(self.worker("list_refs"), refs, "GC preserves exact typed ref metadata")
                tag_local = self.work / "post-gc-tag-local"
                with repository(tag_local, app.MAP_SIZE, create=True) as handle:
                    configure(handle)
                equal(self.worker("fetch", state=str(self.work / "post-gc-tag-fetch"), root=ids["tag-merge"].hex(),
                                  local=str(tag_local), expected=None, ref_kind="tag"), ids["tag-merge"].hex(),
                      "tag-only all-parent closure survives receipt pruning and CAS GC")
                after = self.worker("gc_inspect")
                equal(after["unreachable"], {"count": 0, "bytes": 0}, "GC reinspection remainder")
                equal(after["live"], report["live"], "GC live content preserved")
                with Wire(self, self.target) as wire:
                    equal(wire.call("head", key=key), {"exists": False}, "GC orphan absent")
                gc_local = self.work / "post-gc-local"
                with repository(gc_local, app.MAP_SIZE, create=True) as repo:
                    import_expected(repo, streams["merge"], b"main", None)
                    configure(repo)
                equal(self.worker("fetch", state=str(self.work / "post-gc-fetch"), root=ids["next"].hex(),
                                  local=str(gc_local), expected=None), ids["next"].hex(), "post-GC fetch")
                native_readback(gc_local, ids, records, "next", ids["merge"])
            self.case("client.guarded-cas-gc", guarded_gc)
        def head_delete():
            if self.caps["mode"] == "repository" and "head_delete" not in self.caps["features"]:
                self.worker("delete_head", "unsupported_profile", ref="review", expected=ids["next"].hex(),
                            metadata_only=True, no_mutation=True)
                tip("next")
                return
            receipts = (self.worker("list_receipts") if self.caps["mode"] == "cas-store"
                        or "push_receipts" in self.caps["features"] else None)
            pending = self.work / "delete-fetch"
            self.worker("fetch", "paused", state=str(pending), root=ids["next"].hex(),
                        local=str(local), expected=ids["merge"].hex(),
                        piece_budget=0 if self.caps["mode"] == "cas-store" else 1)
            before = sha256((local / "data.mdb").read_bytes()).hexdigest()
            self.worker("delete_head", "invalid_state", ref="review", expected=ids["merge"].hex(), metadata_only=True)
            tip("next")
            for guard in (None, "absent", "A" * 32, "0" * 31):
                self.worker("delete_head", "invalid_argument", ref="review", expected=guard,
                            metadata_only=True, no_mutation=True)
            equal(self.worker("delete_head", ref="review", expected=ids["next"].hex(), metadata_only=True),
                  None, "guarded head deletion result")
            self.worker("tip", "not_found", ref="review")
            if typed:
                equal(self.worker("tip_tag", ref="review"), ids["tag-merge"].hex(), "head deletion preserves equal-name tag")
            self.worker("delete_head", "not_found", ref="review", expected=ids["next"].hex(), metadata_only=True)
            equal(self.worker("tip", ref="mirror"), ids["base"].hex(), "unrelated head preserved")
            if receipts is not None:
                equal(self.worker("list_receipts"), receipts, "head deletion preserves exact receipts")
            equal(self.worker("lookup", state=str(later), no_payload=True), ids["next"].hex(),
                  "deletion is not publication cancellation")
            self.worker("delete_head", ref="mirror", expected=ids["base"].hex(), metadata_only=True)
            if self.caps["mode"] == "cas-store":
                with Wire(self, self.target) as wire:
                    header = wire.call("get_metadata")
                    check(header.get("exists") is True, "last deletion removed metadata")
                    metadata = decode(wire.payload(header["size"]))
                    equal(metadata["heads"], {}, "last deletion preserves empty heads object")
                if {"list_page", "delete_object"} <= set(self.caps["features"]):
                    check(not (self.work / "retired-source").exists(), "tag-only lifecycle retained source")
                    report = self.worker("gc_inspect")
                    equal(report["heads"], 0, "all remote heads were explicitly deleted")
                    equal(report["tags"], 1, "tag-only publication remains a full retention root")
                    self.worker("gc_collect", expected=report["token"], quiescent=True)
                    tag_only = self.work / "tag-only-no-heads-local"
                    with repository(tag_only, app.MAP_SIZE, create=True) as handle:
                        import_expected(handle, streams["side"], b"discard", None)
                        configure(handle)
                        txn = core.txn_begin(handle, core.TXN_WRITE)
                        try:
                            core.txn_ref_delete_expected(txn, b"discard", ids["side"])
                            core.txn_collect_garbage(txn)
                            core.txn_commit(txn)
                        finally:
                            core.txn_abort(txn)
                    equal(self.worker("fetch", state=str(self.work / "tag-only-no-heads-fetch"), root=ids["tag-merge"].hex(),
                                      local=str(tag_only), expected=None, ref_kind="tag"), ids["tag-merge"].hex(),
                          "tag fetch survives source and all local/remote head deletion plus CAS GC")
                    with repository(tag_only, app.MAP_SIZE) as handle:
                        txn = core.txn_begin(handle, core.TXN_READ)
                        try:
                            equal(core.txn_ref_list(txn), [], "tag-only fetch did not recreate local heads")
                            equal(core.txn_tag_list(txn), [], "tag-only fetch did not adopt local tags")
                            equal(core.txn_tracking_tag_get(txn, b"upstream", b"review").hex(), ids["tag-merge"].hex(),
                                  "tag-only tracking root after GC")
                            for (kind, identifier), (packed, label) in records.items():
                                if label in ("base", "side", "tag-parent", "tag-merge"):
                                    actual = (core.txn_get_datum(txn, identifier) if kind == core.REC_DATUM
                                              else core.txn_get_object(txn, kind, identifier))
                                    equal(actual.hex(), packed.hex(), "tag-only all-parent native record after GC")
                        finally:
                            core.txn_abort(txn)
            elif "list_heads" in self.caps["features"]:
                equal(self.worker("list_heads"), {}, "all explicitly deleted heads absent")
            equal(sha256((local / "data.mdb").read_bytes()).hexdigest(), before,
                  "remote deletion leaves local heads/tracking unchanged")
            equal(resume(pending), ids["next"].hex(), "selected fetch survives all head deletions")
            native_readback(local, ids, records, "next", ids["merge"])
        self.case("client.guarded-head-delete", head_delete)
        def secrets():
            for path in self.work.rglob("*.json"):
                if path.name not in ("intent.json", "seal.json", "binding.json"):
                    continue
                value = decode(path.read_bytes())
                def keys(item):
                    if isinstance(item, dict):
                        check("runtime_options" not in item and not (set(item) & set(self.options))
                              and not (set(item) & set(self.alt_options)), "runtime option in saved state")
                        for nested in item.values():
                            keys(nested)
                    elif isinstance(item, list):
                        for nested in item:
                            keys(nested)
                    elif isinstance(item, str):
                        for supplied in (*self.options.values(), *self.alt_options.values()):
                            if isinstance(supplied, str):
                                check(supplied not in item, "runtime secret value in saved state")
                keys(value)
        self.case("client.runtime-options-not-persisted", secrets)


def seed(source):
    """Tiny native closure with distinct datums/nodes/DAGs/trees and a two-parent merge."""
    from daggerml import core
    from daggerml._sync_files import MAP_SIZE, repository
    ids, records, streams = {}, {}, {}
    with repository(source, MAP_SIZE, create=True) as repo:
        txn = core.txn_begin(repo, core.TXN_WRITE)
        try:
            def put(kind, *args):
                packed = core.object_encode(kind, *args)
                identifier = core.txn_put_object(txn, kind, packed)
                records[(kind, identifier)] = (packed, label)
                return identifier
            for label, value, parents in (("base", 1, ()), ("side", 2, ()), ("merge", 3, ("side", "base")),
                                          ("next", 4, ("merge",)), ("divergent", 5, ()),
                                          ("tag-parent", 6, ("base",)), ("tag-merge", 7, ("tag-parent", "side"))):
                packed = core.datum_encode(core.DATUM_I64, value)
                datum = core.txn_put_datum(txn, packed)
                records[(core.REC_DATUM, datum)] = (packed, label)
                node = put(core.REC_NODE, core.NODE_LITERAL, datum)
                dag = put(core.REC_DAG, node)
                tree = put(core.REC_TREE, b"snapshot", dag)
                ids[label] = put(core.REC_COMMIT, tree, *(ids[parent] for parent in parents))
                core.txn_ref_create(txn, label.encode(), ids[label])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
        for name, identifier in ids.items():
            from native_stream_helpers import export_commit
            streams[name] = export_commit(repo, identifier)
    return ids, records, streams


def native_readback(path, ids, records, selected, head):
    from daggerml import core
    from daggerml._sync_files import MAP_SIZE, repository
    with repository(path, MAP_SIZE) as repo:
        txn = core.txn_begin(repo, core.TXN_READ)
        try:
            equal(core.txn_ref_get(txn, b"main").hex(), head.hex(), "ordinary local head")
            equal(core.txn_tracking_ref_get(txn, b"upstream", b"review").hex(), ids[selected].hex(), "tracking ref")
            report = core.txn_check_integrity(txn)
            check(all(report[key] == 0 for key in ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges")), "native integrity")
            # Independent public core reads, not successful import/status alone.
            expected_labels = ({"base"} if selected == "base" else
                               {"base", "side", "merge", "next"} if selected == "next" else
                               {"base", "side", "merge"})
            for (kind, identifier), (packed, label) in records.items():
                if label not in expected_labels:
                    continue
                actual = (core.txn_get_datum(txn, identifier) if kind == core.REC_DATUM else
                          core.txn_get_object(txn, kind, identifier))
                equal(actual.hex(), packed.hex(), "native packed record/parent/tree/DAG/node/datum readback")
        finally:
            core.txn_abort(txn)


def worker(request):
    from daggerml import core, _incremental_sync as app, remote_adapter
    from daggerml._sync_files import SyncError
    from types import SimpleNamespace
    children, operations = [], []
    original = remote_adapter.subprocess.Popen
    original_write = remote_adapter.AdapterSession._write
    def write(session, operation, fields):
        operations.append(operation)
        return original_write(session, operation, fields)
    remote_adapter.AdapterSession._write = write
    def spawn(*args, **kwargs):
        child = original(*args, **kwargs)
        children.append(child)
        return child
    remote_adapter.subprocess.Popen = spawn
    args = SimpleNamespace(map_size=app.MAP_SIZE, piece_budget=request.get("piece_budget"),
                           runtime_options=request["runtime_options"], timeout=request["timeout"], pack_cache=None)
    operation = request["operation"]
    status, value = "ok", None
    try:
        if operation in ("resume", "lookup"):
            value = app.resume(Path(request["state"]), args, lookup=operation == "lookup")
        elif operation == "fetch":
            from daggerml._sync_files import repository
            path = Path(request["state"])
            path.mkdir()
            with remote_adapter.open_adapter(request["backend"], request["target"], args.runtime_options,
                                             args.timeout, args.map_size) as endpoint:
                ref_kind = request.get("ref_kind", "head")
                caps = app.check_capabilities(endpoint.capabilities(), ref_kind)
                selected = (endpoint.select_tag if ref_kind == "tag" else endpoint.select)("review", request["root"])
                from operation_fixtures import scalar
                intent = scalar("fetch", {"backend": request["backend"], **request["target"]}, ref_kind,
                                "review", request["expected"], selected, repository=request["local"])
                if selected["stream_sha256"] is None:
                    intent["local"]["definition"] = {"backend": request["backend"], "target": request["target"]}
                app.save_state(path, intent)
                local = app.LocalEndpoint(request["local"], args.map_size)
                app.bind_state(path, intent, caps, local.capabilities()["identity"])
            value = app.resume(path, args)
        else:
            with remote_adapter.open_adapter(request["backend"], request["target"], args.runtime_options,
                                             args.timeout, args.map_size) as endpoint:
                if operation == "tip":
                    value = endpoint.tip(request["ref"])
                elif operation == "tip_tag":
                    app.check_capabilities(endpoint.capabilities(), "tag")
                    value = endpoint.tip_tag(request["ref"])
                elif operation == "list_refs":
                    value = endpoint.list_refs()
                elif operation == "list_receipts":
                    value = endpoint.list_receipts()
                elif operation == "inspect_receipt":
                    value = endpoint.inspect_receipt(request["operation_id"])
                elif operation == "prune_receipt":
                    value = endpoint.prune_receipt(request["operation_id"], request["token"])
                elif operation == "delete_head":
                    value = endpoint.delete_head(request["ref"], request["expected"])
                elif operation == "gc_inspect":
                    value = endpoint.gc_inspect()
                elif operation == "gc_collect":
                    value = endpoint.gc_collect(request["expected"], request["quiescent"])
                else:
                    value = endpoint.list_heads()
    except (core.Error, SyncError) as error:
        status = error.status if isinstance(error, SyncError) else error.args[0]
    finally:
        remote_adapter.subprocess.Popen = original
        remote_adapter.AdapterSession._write = original_write
    print(encode({"status": status, "value": value, "operations": operations,
                  "adapter_children": [{"pid": child.pid, "returncode": child.poll()} for child in children],
                  "reaped": all(child.poll() is not None for child in children)}).decode())
    return 0


def object_json(text):
    value = decode(text)
    check(isinstance(value, dict) and "backend" not in value, "target JSON object must omit backend")
    return value


def options(rows):
    result = {}
    for row in rows:
        key, separator, value = row.partition("=")
        check(separator and key and key not in result, "runtime option must be unique KEY=JSON")
        result[key] = decode(value)
    return result


def remove_staged_executable(path, audit=None):
    """Bounded Windows image-teardown/virus-scanner sharing violation retry.

    Adapter processes have already been waited and their handles released. This
    retries only deletion of our private copy, never an adapter operation, and
    persistent lock errors still fail the check rather than leak staging files.
    """
    audit = {} if audit is None else audit
    audit.update(permission_retries=0, removed=False)
    deadline = time.monotonic() + 2
    while True:
        try:
            path.unlink()
            audit["removed"] = True
            return
        except PermissionError:
            audit["permission_retries"] += 1
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)


@contextmanager
def staged(args, work):
    check(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}", args.backend), "invalid backend name")
    env = dict(os.environ)
    if args.executable:
        source = Path(args.executable).absolute()
        check(source.is_file(), "adapter executable not found")
        directory = work / "bin"
        directory.mkdir()
        executable = directory / ("dml-remote-" + args.backend + (".exe" if os.name == "nt" else ""))
        # A symlink preserves Python console-script trampolines and shell wrappers.
        if os.name == "nt":
            shutil.copy2(source, executable)
        else:
            executable.symlink_to(source)
        env["PATH"] = str(directory) + os.pathsep + env.get("PATH", "")
    else:
        executable = shutil.which("dml-remote-" + args.backend)
        check(executable is not None, "adapter not found on PATH")
    cleanup_audit = {}
    try:
        yield env, str(executable), cleanup_audit
    finally:
        if args.executable and os.name == "nt":
            remove_staged_executable(executable, cleanup_audit)


def main(argv=None):
    if argv is None and len(sys.argv) == 3 and sys.argv[1] == "--_worker":
        return worker(decode(sys.argv[2]))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--executable", type=Path)
    parser.add_argument("--backend", required=True)
    parser.add_argument("--target-json", required=True, help="EMPTY disposable workflow target, without backend")
    parser.add_argument("--wire-target-json", help="separate EMPTY disposable wire target")
    parser.add_argument("--runtime-option", action="append", default=[], metavar="KEY=JSON")
    parser.add_argument("--alt-runtime-option", action="append", default=[], metavar="KEY=JSON")
    parser.add_argument("--mode", choices=("auto", "repository", "cas-store"), default="auto")
    parser.add_argument("--timeout", type=float, default=120)
    parser.add_argument("--opaque-repository", action="store_true")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args(argv)
    report = {"ok": False, "checks": []}
    try:
        check(math.isfinite(args.timeout) and args.timeout > 0, "timeout must be positive and finite")
        with TemporaryDirectory(prefix="dml-adapter-check-") as temporary:
            work = Path(temporary).resolve(strict=True)
            with staged(args, work) as (env, executable, cleanup_audit):
                runner = Runner(args, work, env, executable)
                report = runner.report
                report["staging_cleanup"] = cleanup_audit
                report["phase"] = "wire.initial-capabilities-and-close"
                runner.layer_a()
                report["phase"] = "client.workflows"
                runner.layer_b()
                runner.case("wire.all-children-reaped", lambda: check(all(child.poll() is not None for child in runner.children), "unreaped child"))
                report["ok"] = True
                report["phase"] = "completed"
    except (Exception, KeyboardInterrupt) as error:
        report["ok"] = False
        report["error"] = f"{type(error).__name__}: {error}"
        report["error_trace"] = traceback.format_exc()
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_bytes(encode(report) + b"\n")
    if args.json:
        print(encode(report).decode())
    else:
        for row in report["checks"]:
            print(f"{row['status'].upper()}: {row['name']}" + (": " + row["detail"] if "detail" in row else ""))
        print("PASS" if report["ok"] else "FAIL: " + report.get("error", "unknown failure"))
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
