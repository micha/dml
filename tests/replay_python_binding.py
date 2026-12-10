"""Typed operands and lifetime observations for the public core binding."""

from concurrent.futures import ThreadPoolExecutor
from dataclasses import replace
import re
from threading import current_thread

from replay_core import CoreHistory, NO_RESULT, Operation, Suite


HANDLE_STEPS = {
    "track_packed": Operation(("packed", "alias")),
    "link_view": Operation(("packed", "view")),
    "release": Operation(("alias", "alias")),
    "retain_result": Operation(("alias",)),
    "retained_refs": Operation(("alias",), "refs"),
    "retained_integrity": Operation(("alias",), "public_integrity"),
    "retained_remote": Operation(("alias",), "remote"),
    "retained_remotes": Operation(("alias",), "remotes"),
}


def placement(arg):
    for tag in ("keep", "worker"):
        if arg.startswith(f"py:{tag}:"):
            return tag, arg.removeprefix(f"py:{tag}:")
    return "", arg


class BindingHistory(CoreHistory):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.owner = current_thread()
        self.worker = None
        self.finalized = []
        self.retained = {}
        self.last_result = None

    @staticmethod
    def operation(op, args):
        if op in HANDLE_STEPS:
            return HANDLE_STEPS[op]
        if op == "datum_encode" and len(args) >= 4 and args[1] == "py":
            return Operation(("datum_kind",) + ("python",) * (len(args) - 2), "packed")
        if op == "repo_open" and len(args) == 3:
            return Operation(("path", "create", "int"), "repo")
        if op == "datum_members":
            return Operation(("packed",), "members")
        if op == "txn_check_integrity":
            return Operation(("txn",) + ("bool",) * (len(args) - 1), "public_integrity")
        spec = CoreHistory.operation(op, args)
        if args and placement(args[0])[0]:
            if placement(args[0])[0] == "keep" and not spec.ends:
                raise ValueError(f"retaining a consumed handle is not supported for {op}")
            # Retain the exact Python object, even if the native handle ends.
            return replace(spec, ends="")
        return spec

    def txn_slot_unavailable(self, alias, repo):
        # Let the public binding diagnose a second begin on the same repo.
        return alias in self.values["txn"]

    def primary_repo(self, kind, arg):
        if kind in ("repo", "txn"):
            _, arg = placement(arg)
        if kind == "txn" and arg.startswith("py:repo:"):
            return arg.removeprefix("py:repo:")
        if kind == "path":
            return arg.removesuffix("~nul")
        return super().primary_repo(kind, arg)

    def operands(self, op, spec, args):
        if spec.inputs[-1] == "python":
            return [self.resolve("datum_kind", args[0]), self.typed_value(args[2:-1])]
        return super().operands(op, spec, args)

    def resolve(self, kind, arg):
        if kind == "datum_kind":
            return getattr(self.core, "DATUM_" + arg.upper())
        if kind == "alias":
            return placement(arg)[1]
        if kind in ("repo", "txn"):
            _, arg = placement(arg)
        if arg.startswith("py:"):
            return self.typed_value([arg[3:]])
        if kind == "path":
            if arg.endswith("~nul"):
                return bytes(self.path(arg[:-4])) + b"\0suffix"
            return self.path(arg)
        return super().resolve(kind, arg)

    def typed_value(self, operands):
        """Decode a prefix expression, e.g. ["tuple:2", "int:1", "bytes:ff"]."""
        tokens = iter(operands)

        def read():
            token = next(tokens)
            tag, _, text = token.partition(":")
            if tag in ("list", "tuple", "iter", "set", "dict"):
                size = int(text)
                if size < 0:
                    raise ValueError("negative Python container size")
                if tag == "dict":
                    return {read(): read() for _ in range(size)}
                items = [read() for _ in range(size)]
                return {"list": list, "tuple": tuple, "iter": iter, "set": set}[tag](items)
            if tag == "repo":
                return self.resolve(tag, text)
            if tag in ("short_id", "text_id", "mutable_packed", "short_packed"):
                if tag == "short_id":
                    return self.resolve("id", text)[:-1]
                if tag == "text_id":
                    return self.resolve("id", text).hex().encode("ascii")
                packed = self.resolve("packed", text)
                return bytearray(packed) if tag == "mutable_packed" else packed[:-1]
            if tag == "none" and not text:
                return None
            if tag == "bytes":
                return bytes.fromhex(text)
            if tag == "bytearray":
                return bytearray.fromhex(text)
            if tag == "str":
                return bytes.fromhex(text).decode("utf-8")
            if tag in ("int", "float"):
                return {"int": int, "float": float}[tag](text)
            if tag == "bool":
                return {"true": True, "false": False}[text]
            raise ValueError(f"unknown Python operand {token!r}")

        try:
            value = read()
        except StopIteration as error:
            raise ValueError("incomplete Python operand") from error
        if next(tokens, None) is not None:
            raise ValueError("trailing Python operand tokens")
        return value

    def track_packed(self, packed, alias):
        finalized = self.finalized

        class TrackedBytes(bytes):
            def __del__(self):
                finalized.append(alias)

        self.values["packed"][alias] = TrackedBytes(packed)

    @staticmethod
    def link_view(packed, view):
        packed.view = view

    def release(self, kind, alias):
        # Do not resolve to an operand: CoreHistory would still own it while
        # the step is reported, or on the wrong thread.
        del self.values[kind][alias]
        if kind == "txn":
            del self.txn_repos[alias]

    def retain_result(self, alias):
        self.retained[alias] = self.last_result

    def retained_refs(self, alias):
        return self.retained[alias]

    retained_integrity = retained_refs
    retained_remote = retained_refs
    retained_remotes = retained_refs

    def invoke(self, op, spec, operands):
        on_owner = current_thread() is self.owner
        facts = dict(errorClass="", errorTypes=[], nativeCode=0, resultTypes=[], onOwner=on_owner)
        if op in HANDLE_STEPS:
            self_method = getattr(self, op)
            result = self_method(*operands)
            facts["resultTypes"] = result_types(result)
            return "ok", "", result, facts
        try:
            result = getattr(self.core, op)(*operands)
        except (self.core.Error, TypeError, ValueError, OverflowError, RuntimeError) as error:
            facts["errorClass"] = type(error).__name__
            facts["errorTypes"] = [type(arg).__name__ for arg in error.args]
            status, detail = "python_error", str(error)
            if type(error) is self.core.Error and facts["errorTypes"] == ["str", "int", "str"]:
                status, facts["nativeCode"], detail = error.args
            if not re.fullmatch(r"[\x20-\x21\x23-\x5b\x5d-\x7e]*", detail):
                detail = "hex:" + detail.encode("utf-8").hex()
            return status, detail, NO_RESULT, facts
        if op in ("txn_ref_list", "txn_tag_list", "txn_index_list", "txn_tracking_ref_list", "txn_tracking_tag_list", "txn_check_integrity", "txn_remote_get", "txn_remote_list", "txn_push_receipt_list"):
            self.last_result = result
        facts["resultTypes"] = result_types(result)
        return "ok", "", result, facts

    def observe_output(self, output, alias, status, result):
        if output == "members":
            members = [item.hex() for member in result for item in
                       (member if isinstance(member, tuple) else (member,))]
            return "", len(result), members
        if output == "public_integrity":
            report, unreachable = result if isinstance(result, tuple) else (result, [])
            items = [str(part) for pair in report.items() for part in pair]
            for tag, identifier in sorted(unreachable):
                items.extend((str(tag), identifier.hex()))
            return "", 0, items
        return super().observe_output(output, alias, status, result)

    def run(self, op, *args):
        target = args[-1:] if op == "release" else args[:1] if op not in HANDLE_STEPS else ()
        if target and placement(target[0])[0] == "worker":
            if self.worker is None:
                self.worker = ThreadPoolExecutor(max_workers=1)
            row = self.worker.submit(super().run, op, *args, include_error_detail=True).result()
        else:
            row = super().run(op, *args, include_error_detail=True)
        finalized = self.finalized[:]
        self.finalized.clear()
        # Golden input files are replay setup, not paths created by the API.
        return {**row, "finalized": finalized, "paths": sorted(path.name for path in self.directory.iterdir()
                                                               if not path.name.startswith("fixture-"))}

    def close(self):
        if self.worker is not None:
            self.worker.shutdown()
        super().close()


def result_types(value):
    if type(value) in (tuple, list):
        return [f"{type(value).__name__}:{len(value)}", *(kind for item in value for kind in result_types(item))]
    if type(value) is dict:
        return [f"dict:{len(value)}", *(kind for pair in value.items() for item in pair for kind in result_types(item))]
    return [type(value).__name__]


class BindingSuite(Suite):
    history_type = BindingHistory
    operations = (*Suite.operations, "datum_members", *HANDLE_STEPS)

    def __init__(self, binding, scanner):
        if binding != "daggerml.core":
            raise ValueError("Python boundary replay requires the public binding")
        super().__init__(binding, scanner)
