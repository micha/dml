"""Thin result/error adapter for the native guarded merge service."""

from dataclasses import dataclass

from . import core
from ._porcelain_errors import (
    ConflictError, IntegrityError, InvalidArgumentError, MergeConflictError, translate,
)


@dataclass(frozen=True)
class MergeResult:
    outcome: str
    old: bytes
    new: bytes
    parents: tuple[bytes, ...]


def _error(error):
    code, native_code, detail = error.args
    cause = getattr(error, "cause", "ok")
    if code == "conflict":
        result = ConflictError(detail, native_code=native_code)
    elif code == "unsupported_profile" and getattr(error, "stage", "") == "merge.policy":
        result = MergeConflictError(detail, native_code=native_code)
    elif code == "integrity_error":
        result = IntegrityError(detail, status=cause if cause != "ok" else code,
                                native_code=native_code)
    elif code in ("resource_error", "core_error") and cause != "ok":
        result = translate(core.Error(cause, native_code, detail))
    else:
        result = translate(error)
    if hasattr(error, "cause"):
        result.cause, result.stage = error.cause, error.stage
    if hasattr(error, "cleanup_native_code"):
        result.cleanup_native_code = error.cleanup_native_code
        result.cleanup_detail = error.cleanup_detail
    return result


def merge(tx, name, ours, theirs, *, ff_only=False, strict=False):
    """Analyze and apply once in the caller's writer; never commit or retry."""
    if type(ff_only) is not bool or type(strict) is not bool:
        raise InvalidArgumentError("ff_only and strict must be bool")
    try:
        plan = core.merge_plan(tx, core.REF_HEAD, name, ours, theirs, ff_only, strict)
        try:
            value = core.merge_apply(tx, plan)
        finally:
            core.merge_plan_close(plan)
        return MergeResult(value["outcome"], value["old"], value["new"], value["parents"])
    except core.Error as error:
        raise _error(error) from error
