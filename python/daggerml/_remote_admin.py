"""Host-value conversion for native remote maintenance result validation."""

from . import core
from ._sync_files import SyncError, encoded

# Report presentation names; validation and clean-status consistency are native.
DAMAGE = ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges",
          "broken_unreachable_edges", "broken_unreachable_objects")


def validate_result(operation, result):
    try:
        core.endpoint_validate_result(operation, encoded(result))
    except (core.Error, SyncError) as error:
        raise SyncError("protocol_error", "remote maintenance result") from error
    return result
