"""Immutable caller-state reports over native offline administration."""

from dataclasses import dataclass
import json

from . import core, _staging_admin as staging, _operation as operation
from ._sync_files import require

PROFILE = "dml-caller-state-admin-v1"
CLASSES = frozenset({"completed", "pre_mutation_failed", "paused", "outcome_unknown"})


@dataclass(frozen=True)
class StateIssue:
    path: str
    reason: str


@dataclass(frozen=True)
class StateEntry:
    path: str
    classification: str
    action: str | None = None
    profile: str | None = None
    operation_id: str | None = None
    issues: tuple[StateIssue, ...] = ()


@dataclass(frozen=True)
class StateReport:
    profile: str
    path: str
    entries: tuple[StateEntry, ...]
    token: str | None
    cleanup_allowed: bool
    removed_states: int = 0
    removed_files: int = 0
    removed_bytes: int = 0


def lifecycle(state, intent, classification):
    """Forward runtime evidence to the native lifecycle owner."""
    require(classification in CLASSES, "state lifecycle", "invalid_argument")
    with operation.State(state) as saved:
        saved.check_intent(intent)
        saved.mark(classification)


def lifecycle_class(state, intent):
    with operation.State(state) as saved:
        saved.check_intent(intent)
        # Remote ACK awaiting local integration is presented as paused.
        value = saved.info["classification"]
        return "paused" if value == "acknowledged" else value


def _report(raw, removed=None):
    value = json.loads(raw)
    value["entries"] = tuple(StateEntry(**{**row, "issues": tuple(
        StateIssue(**issue) for issue in row["issues"])}) for row in value["entries"])
    if removed is not None:
        counts = staging._counts(removed)
        value.update({name: counts[name] for name in ("removed_states", "removed_files", "removed_bytes")})
    return StateReport(**value)


def _inspect(path):
    return _report(staging._native(core.admin_inspect, path, core.ADMIN_CALLER_STATE))


def _cleanup(path, expected, include_unresolved=False):
    return _report(*staging._native(core.admin_cleanup, path, core.ADMIN_CALLER_STATE,
                                   expected, False, include_unresolved))


def inspect_state(path):
    """Inspect one saved state or a parent of states, without executing it."""
    from ._porcelain_sync import _errors
    with _errors():
        return _inspect(path)


def cleanup_state(path, *, expected, include_unresolved=False):
    """Discard exactly inspected state; unresolved operations require acknowledgment."""
    from ._porcelain_sync import _errors
    with _errors():
        return _cleanup(path, expected, include_unresolved)
