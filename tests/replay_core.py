"""Replay individual DML core operations through a Python binding."""

from contextlib import contextmanager
from dataclasses import dataclass
from functools import partial
from importlib import import_module
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import re
import struct
import hashlib

from trace_support import Replay, inventory_diff, scan_inventory
from fixture_streams import retention_streams


RECORD_TYPES = {"datum": 2, "node": 3, "dag": 4, "tree": 5, "commit": 6}
DATUM_KINDS = {"null": 1, "bool": 2, "i64": 3, "f64": 4, "bytes": 5,
               "string": 6, "uri": 7, "list": 8, "set": 9, "map": 10, "error": 11, "multiset": 12}
NODE_KINDS = {"literal": 1, "subdag": 2, "error": 3}
TXN_MODES = {"read": 1, "write": 2}
FRAME = struct.Struct("<HHI16s")
NO_RESULT = object()


@dataclass(frozen=True)
class Operation:
    inputs: tuple[str, ...]
    output: str = ""
    ends: str = ""
    observes_failure: bool = False


OPERATIONS = {
    "repo_open": Operation(("path", "create"), "repo"),
    "repo_close": Operation(("repo",), ends="repo"),
    "repo_open_readonly": Operation(("path",), "repo"),
    "repo_compact": Operation(("repo", "path")),
    "txn_stats": Operation(("txn",), "stats"),
    "repo_schema": Operation(("repo",), "count"),
    "uri_canonicalize": Operation(("text",), "packed"),
    "txn_begin": Operation(("repo", "mode"), "txn"),
    "txn_commit": Operation(("txn",), ends="txn"),
    "txn_abort": Operation(("txn",), ends="txn"),
    "txn_put_datum": Operation(("txn", "packed"), "id"),
    "txn_get_datum": Operation(("txn", "id"), "packed"),
    "txn_put_object": Operation(("txn", "type", "packed"), "id"),
    "txn_get_object": Operation(("txn", "type", "id"), "packed"),
    "txn_remote_create": Operation(("txn", "name", "name", "text")),
    "txn_remote_get": Operation(("txn", "name"), "remote"),
    "txn_remote_list": Operation(("txn",), "remotes"),
    "txn_remote_delete_expected": Operation(("txn", "name", "name", "text")),
    "txn_push_receipt_get": Operation(("txn", "name"), "packed"),
    "txn_push_receipt_list": Operation(("txn",), "receipts"),
    "txn_push_receipt_delete_expected": Operation(("txn", "name", "packed")),
    "txn_push_receipt_prune_older_than": Operation(("txn", "int"), "count", observes_failure=True),
    "txn_ref_create": Operation(("txn", "name", "id")),
    "txn_ref_update": Operation(("txn", "name", "id")),
    "txn_ref_delete_expected": Operation(("txn", "name", "id")),
    "txn_ref_get": Operation(("txn", "name"), "id"),
    "txn_index_create": Operation(("txn", "name", "id")),
    "txn_index_update": Operation(("txn", "name", "id")),
    "txn_index_delete_expected": Operation(("txn", "name", "id")),
    "txn_index_get": Operation(("txn", "name"), "id"),
    "txn_index_list": Operation(("txn",), "refs"),
    "txn_tag_create": Operation(("txn", "name", "id")),
    "txn_tag_delete_expected": Operation(("txn", "name", "id")),
    "txn_tag_get": Operation(("txn", "name"), "id"),
    "txn_tag_list": Operation(("txn",), "refs"),
    "txn_tracking_ref_get": Operation(("txn", "name", "name"), "id"),
    "txn_tracking_ref_advance_expected": Operation(("txn", "name", "name", "id", "optional_id")),
    "txn_tracking_tag_get": Operation(("txn", "name", "name"), "id"),
    "txn_tracking_tag_list": Operation(("txn",), "refs"),
    "txn_tracking_tag_advance_expected": Operation(("txn", "name", "name", "id", "optional_id")),
    "txn_tracking_tag_delete_expected": Operation(("txn", "name", "name", "id")),
    "txn_ref_list": Operation(("txn",), "refs"),
    "txn_tracking_ref_list": Operation(("txn",), "refs"),
    "txn_tracking_ref_delete_expected": Operation(("txn", "name", "name", "id")),
    "txn_lookup_node": Operation(("txn", "id", "name"), "id"),
    "object_decode": Operation(("packed",), "view"),
    "object_view_parent": Operation(("view", "int"), "id"),
    "object_view_entry": Operation(("view", "int"), "entry"),
    "object_view_binding": Operation(("view", "int"), "entry"),
    "object_view_info": Operation(("view",), "info"),
    "datum_decode": Operation(("packed",), "datum"),
    "repo_apply_batch_file_receipt": Operation(("repo", "path", "path", "batch", "name", "int", "int"), observes_failure=True),
    "repo_lookup_batch_push_receipt": Operation(("repo", "name", "batch", "digest"), observes_failure=True),
    "repo_import_file_tracking_batch_remote_expected": Operation(("repo", "path", "path", "name", "batch", "name", "text"), observes_failure=True),
    "repo_apply_tracking": Operation(("repo", "name", "name", "id", "name", "optional_id")),
    "repo_import_file": Operation(("repo", "path", "path"), "id", observes_failure=True),
    "repo_import_file_staged": Operation(("repo", "path", "path", "name"), "id", observes_failure=True),
    "txn_export_record_file": Operation(("txn", "type", "id", "path")),
    "repo_import_incremental_file_expected_receipt": Operation(("repo", "path", "path", "name", "optional_id", "name", "bool", "int", "int"), "id", observes_failure=True),
    "repo_lookup_incremental_file_push_receipt": Operation(("repo", "name", "name", "optional_id", "id", "digest", "bool"), "id", observes_failure=True),
    "repo_import_file_expected_force": Operation(("repo", "path", "path", "name", "optional_id"), "id", observes_failure=True),
    "repo_import_file_expected": Operation(("repo", "path", "path", "name", "optional_id"), "id", observes_failure=True),
    "repo_import_file_tracking": Operation(("repo", "path", "path", "name", "name", "optional_id"), "id", observes_failure=True),
    "repo_import_file_tracking_tag": Operation(("repo", "path", "path", "name", "name", "optional_id"), "id", observes_failure=True),
    "repo_import_file_tracking_remote_expected": Operation(("repo", "path", "path", "name", "name", "optional_id", "name", "text"), "id", observes_failure=True),
    "repo_import_file_tracking_tag_remote_expected": Operation(("repo", "path", "path", "name", "name", "optional_id", "name", "text"), "id", observes_failure=True),
    "repo_import_incremental_file_tag_receipt": Operation(("repo", "path", "path", "name", "name", "int", "int"), "id", observes_failure=True),
    "repo_lookup_incremental_file_tag_push_receipt": Operation(("repo", "name", "name", "id", "digest"), "id", observes_failure=True),
    "txn_collect_garbage": Operation(("txn",), "count", observes_failure=True),
    "txn_check_integrity": Operation(("txn",), "integrity"),
}

def object_operands(args):
    if len(args) >= 2:
        kind, arity = args[0], len(args) - 2
        if kind == "node" and arity in (1, 2):
            return ("type", "id") if arity == 1 else ("type", "node_kind", "id")
        if kind == "dag" and arity % 2 == 1:
            return ("type", "id") + ("name", "id") * (arity // 2)
        if kind == "tree" and arity % 2 == 0:
            return ("type",) + ("name", "id") * (arity // 2)
        if kind == "commit" and arity >= 1:
            return ("type",) + ("id",) * arity
    raise ValueError("unsupported object encoder arguments")


def operation_for(op, args):
    if op in ("txn_tracking_ref_list", "txn_tracking_tag_list") and len(args) == 2:
        return Operation(("txn", "optional_name"), "refs")
    if op == "object_encode":
        return Operation(object_operands(args), "packed")
    if op == "datum_encode":
        if not args or args[0] not in DATUM_KINDS:
            raise ValueError("unsupported datum encoder kind")
        if args[0] == "map":
            if len(args) < 2 or len(args) % 2:
                raise ValueError("map encoding needs key/value ID pairs and an output alias")
            return Operation(("datum_kind",) + ("id",) * (len(args) - 2), "packed")
        if args[0] in ("list", "set", "multiset"):
            return Operation(("datum_kind",) + ("id",) * (len(args) - 2), "packed")
        scalar = {"null": "null", "bool": "bool", "i64": "int", "f64": "float",
                  "bytes": "text", "string": "text", "uri": "text", "error": "id"}
        return Operation(("datum_kind", scalar[args[0]]), "packed")
    return OPERATIONS[op]


def frame_items(data):
    """Observe one exported DMLL record frame without native decoding."""
    if len(data) < FRAME.size:
        raise ValueError("short exported record frame header")
    tag, reserved, length, identifier = FRAME.unpack_from(data)
    if tag not in range(2, 7) or reserved or not 0 < length <= 16 * 1024**2:
        raise ValueError("invalid exported record frame")
    if len(data) < FRAME.size + length:
        raise ValueError("short exported record frame payload")
    if len(data) > FRAME.size + length:
        raise ValueError("trailing exported record frame bytes")
    return [str(tag), identifier.hex(), data[FRAME.size:].hex()]


class CoreHistory:
    def __init__(self, core, scanner, directory, *, status_results=True):
        self.core = core
        self.status_results = status_results
        self.scanner = scanner
        self.directory = directory
        self.values = {kind: {} for kind in ("repo", "txn", "packed", "id", "view")}
        self.txn_repos = {}
        self.before = {}
        self.fixture_streams = retention_streams()

    def path(self, alias):
        # Literal wire inputs are test fixtures, not composite native operations.
        # They contain the exact bytes independently specified by Quint.
        literal = alias.removeprefix("file:")
        raw, sep, drop = literal.partition("~")
        if raw in self.fixture_streams:
            data = self.fixture_streams[raw]
            if sep:
                data = data[:-int(drop)]
            path = self.directory / ("fixture-" + hashlib.sha256(alias.encode()).hexdigest())
            if not path.exists():
                path.write_bytes(data)
            return path
        if re.fullmatch(r"(?:[0-9a-f]{2})+", raw) and (len(raw) > 32 or alias.startswith("file:")):
            data = bytes.fromhex(raw)
            if sep:
                data = data[:-int(drop)]
            path = self.directory / ("fixture-" + hashlib.sha256(alias.encode()).hexdigest())
            if not path.exists():
                path.write_bytes(data)
            return path
        if not re.fullmatch(r"[a-z][a-z0-9_-]*", alias):
            raise ValueError(f"invalid repository alias {alias!r}")
        return self.directory / alias

    def resolve(self, kind, arg):
        if kind == "batch":
            if arg == "none":
                return []
            rows = []
            for encoded in arg.split(';'):
                ref_kind, name, op, expected, target = encoded.split('|')
                rows.append(dict(kind=ref_kind, name=name, op=op,
                    expected=None if expected == 'none' else self.resolve('id', expected).hex(),
                    target=None if target == 'none' else self.resolve('id', target).hex()))
            return rows
        if kind == "optional_id":
            return None if arg == "none" else self.resolve("id", arg)
        if kind == "optional_name":
            return None if arg == "none" else self.resolve("name", arg)
        if kind == "digest":
            return bytes.fromhex(arg)
        if kind in ("packed", "id") and arg.startswith("hex:"):
            return bytes.fromhex(arg[4:])
        if kind in self.values:
            if arg not in self.values[kind] and kind in ("packed", "id") and re.fullmatch(r"(?:[0-9a-f]{2})+", arg):
                return bytes.fromhex(arg)
            return self.values[kind][arg]
        if kind == "path":
            return str(self.path(arg))
        if kind == "create":
            return {"create": True, "existing": False}[arg]
        if kind == "mode":
            return TXN_MODES[arg]
        if kind == "type":
            return RECORD_TYPES[arg]
        if kind == "datum_kind":
            return DATUM_KINDS[arg]
        if kind == "node_kind":
            return NODE_KINDS[arg]
        if kind in ("name", "text"):
            return arg.encode("utf-8")
        if kind == "int":
            return int(arg)
        if kind == "float":
            return float(arg)
        if kind == "bool":
            return {"true": True, "false": False}[arg]
        if kind == "null" and arg == "none":
            return None
        raise ValueError(f"unsupported argument kind {kind}")

    def observe_output(self, output, alias, status, result):
        value, count, items = "", 0, []
        if output in ("packed", "id"):
            value = result.hex()
        elif output == "view":
            result, reference, count = result
            value = reference.hex()
            self.values["id"][alias] = reference
        elif output == "entry":
            result, name = result
            value, items = result.hex(), [name.hex()]
            output = "id"
        elif output == "datum":
            payload, count = result
            value = payload.hex()
        elif output == "count":
            count = result
        elif output in ("refs", "remotes", "receipts"):
            count = len(result)
            items = [part.hex() for row in result for part in row]
        elif output == "remote":
            count = len(result)
            items = [part.hex() for part in result]
        elif output == "info":
            record_type, count = result
            value = str(record_type)
        elif output == "stats":
            fields = ("map_size", "page_size", "depth", "branch_pages", "leaf_pages", "overflow_pages",
                      "entries", "snapshot_txn_id", "last_page_number", "last_txn_id", "max_readers",
                      "num_readers", "schema", "datums", "nodes", "dags", "trees", "commits", "heads",
                      "tags", "index", "tracking", "named_remotes", "push_receipts", "unknown_malformed")
            items = [str(result[field]) for field in fields]
        elif output == "integrity":
            report, unreachable = result if isinstance(result, tuple) else (result, [])
            items = [str(number) for number in (report.values() if isinstance(report, dict) else report)]
            for tag, identifier in sorted(unreachable):
                items.extend((str(tag), identifier.hex()))
        if status == "ok" and output in self.values:
            self.values[output][alias] = result
        return value, count, items

    operation = staticmethod(operation_for)

    def primary_repo(self, kind, arg):
        if kind in ("repo", "path"):
            return arg
        if kind == "txn":
            return self.txn_repos[arg]
        return ""

    def operands(self, op, spec, args):
        native_args = [self.resolve(kind, arg) for kind, arg in zip(spec.inputs, args)]
        if op == "datum_encode" and args[0] == "map":
            return [native_args[0], list(zip(native_args[1::2], native_args[2::2], strict=True))]
        if op == "datum_encode" and args[0] in ("list", "set", "multiset"):
            return [native_args[0], native_args[1:]]
        return native_args

    def invoke(self, op, spec, operands):
        try:
            result = getattr(self.core, op)(*operands)
        except self.core.Error as error:
            if (len(error.args) != 3 or not isinstance(error.args[0], str)
                    or not isinstance(error.args[1], int) or not isinstance(error.args[2], str)):
                raise
            status, _, detail = error.args
            return status, detail, NO_RESULT, {}
        if spec.observes_failure and self.status_results:
            status, result = result
            return status, "", result, {}
        return "ok", "", result, {}

    def txn_slot_unavailable(self, alias, repo):
        return alias in self.txn_repos or repo in self.txn_repos.values()

    def run(self, op, *args, include_error_detail=False):
        spec = self.operation(op, args)
        has_alias = spec.output in ("txn", "packed", "id", "view", "entry")
        if len(args) != len(spec.inputs) + has_alias:
            raise ValueError(f"wrong argument count for {op}")
        out = args[-1] if has_alias else ""
        primary = self.primary_repo(spec.inputs[0], args[0])
        if spec.output == "repo":
            out = primary
            if out in self.values["repo"]:
                raise ValueError("close the repository before reopening it")
        if spec.output == "txn" and self.txn_slot_unavailable(out, primary):
            raise ValueError("end the active transaction before starting another for this repository")

        native_args = self.operands(op, spec, args)
        status, detail, result, facts = self.invoke(op, spec, native_args)
        value, count, items = "", 0, []
        if result is not NO_RESULT:
            value, count, items = self.observe_output(spec.output, out, status, result)
        if status == "ok" and op == "txn_export_record_file":
            items = frame_items(self.path(args[3]).read_bytes())
        if status == "ok":
            if op in ("repo_open", "repo_open_readonly") and self.scanner is not None:
                self.before.setdefault(primary, {})
            elif op == "repo_compact" and self.scanner is not None:
                self.before.setdefault(args[1], {})
            elif op == "txn_begin":
                self.txn_repos[out] = primary
        if spec.ends and (spec.ends == "txn" or status == "ok"):
            del self.values[spec.ends][args[0]]
            if spec.ends == "txn":
                del self.txn_repos[args[0]]

        if op == "repo_compact":
            primary = args[1]  # Destination additions; source observations remain otherChanges.
        changes, other_changes = [], []
        for repo, before in self.before.items():
            after = scan_inventory(self.scanner, self.path(repo))
            (changes if repo == primary else other_changes).extend(inventory_diff(before, after))
            self.before[repo] = after
        observed = dict(op=op, args=list(args), status=status, value=value, count=count, items=items,
                        changes=changes, otherChanges=other_changes, **facts)
        if include_error_detail:
            observed["detail"] = detail
        return observed

    def close(self):
        # Safety net for invalid histories, not a modeled transition.
        self.values["txn"].clear()
        self.values["repo"].clear()


WORKFLOW_NATIVE_DEFAULTS = {"nativeStatus": "", "nativeValue": "", "nativeCount": 0, "nativeItems": []}


class WorkflowNative:
    """Dispatch one public core call per native step in a workflow history."""

    def __init__(self, core, directory):
        self.history = CoreHistory(core, None, directory, status_results=False)

    def run(self, op, *args):
        row = self.history.run(op, *args)
        return {"op": "native", "args": [op, *args], "nativeStatus": row["status"],
                "nativeValue": row["value"], "nativeCount": row["count"], "nativeItems": row["items"]}

    def resolve_id(self, alias):
        return self.history.resolve("id", alias).hex()

    def cli_operand(self, arg):
        return self.resolve_id(arg.removeprefix("native:")) if arg.startswith("native:") else arg

    def require_closed(self):
        if self.history.values["repo"] or self.history.values["txn"]:
            raise ValueError("end native transactions and close repositories before workflow operations")

    def __enter__(self):
        return self

    def __exit__(self, typ, value, traceback):
        try:
            if typ is None:
                self.require_closed()
        finally:
            self.history.close()


class Suite:
    history_type = CoreHistory
    operations = (*OPERATIONS, "object_encode", "datum_encode")

    def __init__(self, binding, scanner):
        self.status_results = binding != "daggerml.core"
        if binding == "daggerml.core":
            self.core = import_module(binding)
        else:
            spec = spec_from_file_location("_dml_core", Path(binding).absolute())
            if spec is None or spec.loader is None:
                raise ValueError(f"Cannot load the private DML binding at {binding}")
            self.core = module_from_spec(spec)
            spec.loader.exec_module(self.core)
        self.scanner = scanner

    @contextmanager
    def history(self, directory, requests=()):
        history = self.history_type(self.core, self.scanner, directory, status_results=self.status_results)
        # Frame literal golden inputs before the public-API request sequence.
        for request in requests:
            for operand in request["args"]:
                raw = operand.removeprefix("file:").partition("~")[0]
                if raw in history.fixture_streams or operand.startswith("file:") or (
                        len(raw) > 32 and re.fullmatch(r"(?:[0-9a-f]{2})+", raw)):
                    history.path(operand)
        try:
            yield Replay({op: partial(history.run, op) for op in self.operations})
            if history.values["repo"] or history.values["txn"]:
                raise ValueError("history must explicitly end transactions and close the repository")
        finally:
            history.close()
