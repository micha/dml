module incremental_native_rules {
  import transfer_rules as r from "./transfer_rules"
  import incremental_native_histories as h from "./incremental_native_histories"
  type Observation = { attempts: List[r::Attempt] }
  pure def historyVerdicts(o: Observation): List[str] = r::historyVerdicts(o)
  pure def verdictAccepted(v: str): bool = r::verdictAccepted(v)
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val rows = e.foldl(List(), (out, row) => out.concat(row.attempts))
    all { e.length() == 1, v.length() == 1, rows.length() == h::requests.length(),
      rows.select(a => a.op == "txn_export_record_file" and a.status == "ok").length() == 5,
      Set("storage_error", "not_found", "invalid_state").forall(status => r::hasMatch(rows, a => a.op == "txn_export_record_file" and a.status == status)),
      rows.select(a => a.op == h::receive and a.status == "ok").length() == 4,
      rows.select(a => a.op == h::inspect and a.status == "ok").length() == 2,
      rows.select(a => a.op == h::inspect and a.status == "invalid_state").length() == 3,
      r::hasMatch(rows, a => a.op == h::receive and a.status == "invalid_state"),
      r::hasMatch(rows, a => a.op == h::inspect and a.status == "not_found"),
      r::hasMatch(rows, a => a.op == "txn_collect_garbage" and a.count > 0),
      Set("ok", "not_found", "invalid_argument").forall(status => r::hasMatch(rows,
        a => a.op == "txn_push_receipt_get" and a.status == status)),
      Set("ok", "invalid_state", "not_found", "invalid_argument").forall(status => r::hasMatch(rows,
        a => a.op == "txn_push_receipt_delete_expected" and a.status == status)),
      r::hasMatch(rows, a => a.op == "txn_push_receipt_list" and a.count == 2),
      r::hasMatch(rows, a => a.op == "txn_push_receipt_list" and a.count == 0),
      r::hasMatch(rows, a => a.op == "txn_commit" and a.status == "invalid_state") }
  }
  pure val controlsPass = {
    val a: r::Attempt = { op: "txn_export_record_file", args: List("txn", "datum", "first", "frame"),
      status: "ok", value: "", count: 0, items: List("wrong"), changes: List(), otherChanges: List() }
    val p = { ...r::ok(r::initial, ""), items: List("2", "id", "packed") }
    not(verdictAccepted(r::verdict(r::initial, p, a))) and r::controlsPass
  }
}
