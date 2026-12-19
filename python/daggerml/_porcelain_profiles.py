"""Role names and host wrappers for native read-only porcelain queries."""

from . import core
from ._porcelain_errors import InvalidStateError


_ROLES = core.author_roles()
ROLE_IDS = {role: index for index, role in enumerate(_ROLES)}
COLLECTION_ROLES = dict(zip((core.DATUM_LIST, core.DATUM_SET, core.DATUM_MAP), _ROLES[1:4]))
PROJECTION_ROLES = dict(zip((core.DATUM_LIST, core.DATUM_SET, core.DATUM_MAP), _ROLES[4:7]))
MAP_KEY_ROLE, WIP_ROLE = _ROLES[7:9]
MAP_INSERT_ROLE = _ROLES[9]
COLLECTION_ROLES[core.DATUM_MULTISET] = _ROLES[10]
PROJECTION_ROLES[core.DATUM_MULTISET] = _ROLES[11]

# Fixed language intents, not a handler registry or callable/binding lookup.
# Construction and projection use the same profiles as mixed put/traversal.
INTRINSIC_ROLES = {
    "dml://builtin/list": COLLECTION_ROLES[core.DATUM_LIST],
    "dml://builtin/set": COLLECTION_ROLES[core.DATUM_SET],
    "dml://builtin/multiset": COLLECTION_ROLES[core.DATUM_MULTISET],
    "dml://builtin/map": COLLECTION_ROLES[core.DATUM_MAP],
    "dml://builtin/map/empty": COLLECTION_ROLES[core.DATUM_MAP],
    "dml://builtin/list/get": PROJECTION_ROLES[core.DATUM_LIST],
    "dml://builtin/set/get": PROJECTION_ROLES[core.DATUM_SET],
    "dml://builtin/map/get": PROJECTION_ROLES[core.DATUM_MAP],
    "dml://builtin/map/key": MAP_KEY_ROLE,
    "dml://builtin/map/insert": MAP_INSERT_ROLE,
}


def _source_names(role, count):
    return core.author_source_names(ROLE_IDS[role], count)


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
