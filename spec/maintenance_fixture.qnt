module maintenance_fixture {
  import ref_rules.* from "./ref_rules"
  type Check = { op: str, args: List[str], status: str, value: str, count: int,
    items: List[str], changes: List[Change], stats: bool }
  pure def call(op: str, args: List[str]): Check = { op: op, args: args, status: "ok",
    value: "", count: 0, items: List(), changes: List(), stats: false }
  pure def failed(op: str, args: List[str], status: str): Check = { ...call(op, args), status: status }
  pure val schemaAdded = { kind: "added", key: schemaKey, before: "", after: schema }
  pure val datumAdded = { kind: "added", key: literal.key, before: "", after: literal.packed }
  pure def beginMaintenance(mode: str): Check = call("txn_begin", List("source", mode, "txn"))
  pure val abortMaintenance = call("txn_abort", List("txn"))
  pure def statsMaintenance(datums: int): Check = { ...call("txn_stats", List("txn")), stats: true,
    items: List("1", if (datums == 1) "1" else "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0", "0") }
  pure val seedMaintenance: List[Check] = List(
    beginMaintenance("write"),
    { ...call("datum_encode", List("i64", "42", "packed")), value: literal.packed },
    { ...call("txn_put_datum", List("txn", "packed", "datum")), value: literal.id },
    statsMaintenance(1),
    failed("repo_compact", List("source", "busy"), "invalid_state"))
  pure def scenarioMaintenance(commitWrite: bool): List[Check] = List(
    { ...call("repo_open", List("source", "create")), changes: List(schemaAdded) },
    beginMaintenance("read"), statsMaintenance(0),
    failed("repo_compact", List("source", "busy-read"), "invalid_state"), abortMaintenance)
    .concat(seedMaintenance).concat(List(
      if (commitWrite) { ...call("txn_commit", List("txn")), changes: List(datumAdded) } else abortMaintenance,
      beginMaintenance("read"), statsMaintenance(if (commitWrite) 1 else 0), abortMaintenance,
      { ...call("repo_compact", List("source", "clone")),
        changes: if (commitWrite) List(schemaAdded, datumAdded) else List(schemaAdded) },
      failed("repo_compact", List("source", "clone"), "invalid_state"),
      failed("repo_compact", List("source", "source"), "invalid_argument"),
      call("repo_close", List("source")),
      call("repo_open_readonly", List("clone")),
      failed("txn_begin", List("clone", "write", "denied"), "invalid_state"),
      call("txn_begin", List("clone", "read", "txn")), statsMaintenance(if (commitWrite) 1 else 0),
      abortMaintenance, call("repo_close", List("clone"))))
  pure val maintenanceChecks = List(scenarioMaintenance(false), scenarioMaintenance(true))
}
