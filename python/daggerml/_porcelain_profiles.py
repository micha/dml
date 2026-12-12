"""Role names and host wrappers for native read-only porcelain queries."""

from . import core
from ._porcelain_errors import InvalidStateError


COLLECTION_ROLES = {
    core.DATUM_LIST: "dml-porcelain-list-v1",
    core.DATUM_SET: "dml-porcelain-set-v1",
    core.DATUM_MAP: "dml-porcelain-map-v1",
}
PROJECTION_ROLES = {
    core.DATUM_LIST: "dml-porcelain-list-get-v1",
    core.DATUM_SET: "dml-porcelain-set-get-v1",
    core.DATUM_MAP: "dml-porcelain-map-get-v1",
}
MAP_KEY_ROLE = "dml-porcelain-map-key-v1"
WIP_ROLE = "dml-porcelain-wip-v1"


def _query(tx, identifier, dag_id=None):
    return core.profile_resolve(tx, core.REC_NODE if dag_id is None else core.REC_DAG,
                                identifier if dag_id is None else dag_id)


def _is_wip_root(tx, identifier, dag_id=None):
    return _query(tx, identifier, dag_id)["classification"] == "incomplete"


def _resolve_node(tx, identifier, dag_id=None):
    result = _query(tx, identifier, dag_id)
    if result["classification"] == "incomplete":
        raise InvalidStateError("DAG is still in progress")
    return result["node_kind"], result["datum_id"]


def _profile(tx, identifier):
    result = core.profile_recognize(tx, identifier)
    if result["classification"] == "incomplete":
        raise InvalidStateError("DAG is still in progress")
    return bool(result["role"]) and result["classification"] in ("valid", "failed")
