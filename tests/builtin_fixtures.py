"""Independent test-only constructors for intentionally malformed builtin DAGs."""
from daggerml import builtin, core


def _put_object(tx, kind, *fields):
    return core.txn_put_object(tx, kind, core.object_encode(kind, *fields))


def _put_literal(tx, kind, value):
    datum = core.txn_put_datum(tx, core.datum_encode(kind, value))
    return core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, core.NODE_LITERAL, datum))


def _record(tx, role, *, fields=(), links=(), root=b"role"):
    nodes = {b"role": _put_literal(tx, core.DATUM_STRING, role), **dict(fields)}
    nodes.update((name, core.txn_put_object(tx, core.REC_NODE,
                  core.object_encode(core.REC_NODE, core.NODE_SUBDAG, dag))) for name, dag in links)
    return core.txn_put_object(tx, core.REC_DAG,
                              core.object_encode(core.REC_DAG, nodes[root],
                                                 *(item for pair in nodes.items() for item in pair)))


def _lookup(tx, dag, name):
    try:
        return core.txn_lookup_node(tx, dag, name)
    except core.Error as error:
        if (error.args[0], error.args[2]) != ("not_found", "node name was not found in this DAG"):
            raise
        raise builtin.BuiltinError(f"missing builtin profile field {name!r}") from error
