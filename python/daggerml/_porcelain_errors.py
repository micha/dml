"""Typed errors for the local Python porcelain (the native API is unchanged)."""


class DmlError(RuntimeError):
    """A porcelain guard or native failure, with stable native diagnostics."""

    status = "error"

    def __init__(self, detail, *, status=None, native_code=0):
        self.status = status or type(self).status
        self.native_code = native_code
        self.detail = str(detail)
        super().__init__(self.detail)


class DagExecutionError(DmlError):
    """Value access reached a failed DAG; the recorded Error remains inspectable."""

    status = "dag_execution_error"

    def __init__(self, error):
        from ._porcelain_datums import Error
        if type(error) is not Error:
            raise InvalidArgumentError("DagExecutionError requires an Error")
        self.error = error
        super().__init__(f"{error.type}: {error.message}" if error.type is not None
                         else "DAG execution failed")


class NotFoundError(DmlError, KeyError):
    status = "not_found"


class InvalidArgumentError(DmlError, ValueError):
    status = "invalid_argument"


class InvalidStateError(DmlError):
    status = "invalid_state"


class UnsupportedProfileError(DmlError):
    status = "unsupported_profile"


class IntegrityError(DmlError):
    status = "integrity_error"


class MapFullError(DmlError):
    status = "map_full"


class StorageError(DmlError):
    status = "storage_error"


class ConflictError(InvalidStateError):
    """An observed branch tip or pinned remote definition no longer matches."""


class MergeConflictError(ConflictError):
    """Divergence, conflicting Tree edits or an unsupported merge topology."""


class OutcomeUnknownError(DmlError):
    """Publication may have happened; inspect the preserved operation explicitly."""

    status = "outcome_unknown"


class PausedError(DmlError):
    """Payload budget exhausted; explicitly resume the preserved operation."""

    status = "paused"


def translate(error):
    status, native_code, detail = error.args
    category = getattr(error, "cause", status) if status in ("resource_error", "core_error") else status
    cls = {
        "not_found": NotFoundError,
        "invalid_argument": InvalidArgumentError,
        "invalid_bounds": InvalidArgumentError,
        "invalid_header": IntegrityError,
        "invalid_kind": InvalidArgumentError,
        "invalid_payload": InvalidArgumentError,
        "invalid_utf8": InvalidArgumentError,
        "unsupported_schema": IntegrityError,
        "invalid_state": InvalidStateError,
        "conflict": ConflictError,
        "unsupported_profile": UnsupportedProfileError,
        "integrity_error": IntegrityError,
        "map_full": MapFullError,
        "storage_error": StorageError,
    }.get(category, DmlError)
    result = cls(detail, status=status, native_code=native_code)
    if hasattr(error, "cause"):
        result.cause, result.stage = error.cause, error.stage
    if hasattr(error, "cleanup_native_code"):
        result.cleanup_native_code = error.cleanup_native_code
        result.cleanup_detail = error.cleanup_detail
    return result
