"""Exact application-level collection profiles over unchanged native records."""

from . import core
from ._porcelain_errors import IntegrityError, InvalidStateError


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


def _node(tx, identifier):
    view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, identifier))
    return core.object_view_info(view)[1], target


def _wip_envelope(tx, identifier):
    view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
    fields = {name.decode("ascii"): node for node, name in
              (core.object_view_binding(view, index) for index in range(count))}
    if fields.get("value") != root or "role" not in fields:
        return False
    if set(fields) != {"role", "value"} | {f"pin.{i}" for i in range(count - 2)}:
        return False
    kind, role_id = _node(tx, fields["role"])
    if kind != core.NODE_LITERAL:
        return False
    role, kind = core.datum_decode(core.txn_get_datum(tx, role_id))
    if kind != core.DATUM_STRING or role != WIP_ROLE.encode("ascii"):
        return False
    kind, target = _node(tx, root)
    return kind == core.NODE_ERROR or (kind == core.NODE_LITERAL and
        core.datum_decode(core.txn_get_datum(tx, target))[1] == core.DATUM_NULL)


def _is_wip_dag(tx, identifier):
    """A user DAG whose root points to the exact private retention envelope."""
    _, root, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
    kind, target = _node(tx, root)
    return kind == core.NODE_SUBDAG and _wip_envelope(tx, target)


def _is_wip_root(tx, identifier, dag_id=None):
    """Recognize in-progress roots even through ordinary sub-DAG aliases."""
    seen = set()
    while True:
        if dag_id is not None:
            if _wip_envelope(tx, dag_id) or _is_wip_dag(tx, dag_id):
                return True
            _, identifier, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, dag_id))
        if identifier in seen:
            raise IntegrityError("cycle in nested node/DAG roots")
        seen.add(identifier)
        kind, target = _node(tx, identifier)
        if kind != core.NODE_SUBDAG:
            return False
        dag_id = target


def _resolve_node(tx, identifier, dag_id=None):
    """Resolve kind and datum ID, detecting cycles and unfinished WIP roots."""
    seen = set()
    if dag_id is not None:
        if _wip_envelope(tx, dag_id) or _is_wip_dag(tx, dag_id):
            raise InvalidStateError("DAG is still in progress")
        _, identifier, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, dag_id))
    while True:
        if identifier in seen:
            raise IntegrityError("cycle in nested node/DAG roots")
        seen.add(identifier)
        kind, target = _node(tx, identifier)
        if kind in (core.NODE_LITERAL, core.NODE_ERROR):
            return kind, target
        if kind != core.NODE_SUBDAG:
            raise IntegrityError("unsupported native node kind")
        if _wip_envelope(tx, target) or _is_wip_dag(tx, target):
            raise InvalidStateError("DAG is still in progress")
        _, identifier, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, target))


def _profile(tx, identifier):
    """Recognize only a complete, value-consistent native operation profile.

    No names are reserved in user DAGs. Near matches, including unknown roles,
    extra fields and mismatched member/source values, remain ordinary DAGs.
    Native read failures still propagate rather than concealing damaged storage.
    """
    view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
    fields = {name.decode("ascii"): node for node, name in
              (core.object_view_binding(view, index) for index in range(count))}
    if fields.get("value") != root or "role" not in fields:
        return False
    root_kind, datum_id = _node(tx, root)
    role_kind, role_id = _node(tx, fields["role"])
    if root_kind not in (core.NODE_LITERAL, core.NODE_ERROR) or role_kind != core.NODE_LITERAL:
        return False
    role, kind = core.datum_decode(core.txn_get_datum(tx, role_id))
    if kind != core.DATUM_STRING:
        return False
    role = role.decode("utf-8")
    packed = core.txn_get_datum(tx, datum_id)
    _, kind = core.datum_decode(packed)
    if role in COLLECTION_ROLES.values():
        if root_kind != core.NODE_LITERAL or COLLECTION_ROLES.get(kind) != role:
            return False
        members = core.datum_members(packed)
        if kind == core.DATUM_MAP:
            expected = {"role", "value"} | {f"{part}.{i}" for i in range(len(members))
                                                  for part in ("key", "item")}
            if set(fields) != expected:
                return False
            actual = tuple((_resolve_node(tx, fields[f"key.{i}"])[1],
                            _resolve_node(tx, fields[f"item.{i}"])[1]) for i in range(len(members)))
            return dict(actual) == dict(members) and len(dict(actual)) == len(members)
        expected = {"role", "value"} | {f"member.{i}" for i in range(len(members))}
        if set(fields) != expected:
            return False
        actual = tuple(_resolve_node(tx, fields[f"member.{i}"])[1] for i in range(len(members)))
        return actual == members if kind == core.DATUM_LIST else (
            len(set(actual)) == len(members) and set(actual) == set(members))
    source_kind = next((source for source, name in PROJECTION_ROLES.items() if name == role), None)
    if role == MAP_KEY_ROLE:
        source_kind = core.DATUM_MAP
    if source_kind is None:
        return False
    selector = "index" if source_kind == core.DATUM_LIST else "key"
    if set(fields) != {"role", "value", "container", selector}:
        return False
    container_id = _resolve_node(tx, fields["container"])[1]
    container = core.txn_get_datum(tx, container_id)
    if core.datum_decode(container)[1] != source_kind:
        return False
    members = core.datum_members(container)
    key_id = _resolve_node(tx, fields[selector])[1]
    if source_kind == core.DATUM_LIST:
        payload, key_kind = core.datum_decode(core.txn_get_datum(tx, key_id))
        if key_kind != core.DATUM_I64:
            return False
        index = int.from_bytes(payload, "little", signed=True)
        return -len(members) <= index < len(members) and members[index] == datum_id
    if source_kind == core.DATUM_SET:
        return key_id in members and key_id == datum_id
    values = dict(members)
    return key_id in values and datum_id == (key_id if role == MAP_KEY_ROLE else values[key_id])
