module tag_transport_rules {
  import transfer_rules as r from "./transfer_rules"
  import tag_transport_histories as h from "./tag_transport_histories"
  type Observation = { attempts: List[r::Attempt] }
  pure def historyVerdicts(o: Observation): List[str] = r::historyVerdicts(o)
  pure def verdictAccepted(v: str): bool = r::verdictAccepted(v)
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = {
    val rows = e.foldl(List(), (out, row) => out.concat(row.attempts))
    all { e.length() == 1, v.length() == 1, rows.length() == h::requests.length(),
      rows.select(a => a.op == h::receive and a.status == "ok").length() == 3,
      Set("invalid_state", "invalid_argument").forall(status =>
        r::hasMatch(rows, a => a.op == h::receive and a.status == status)),
      rows.select(a => a.op == h::track and a.status == "ok").length() == 3,
      r::hasMatch(rows, a => a.op == h::track and a.status == "invalid_state"),
      Set("ok", "invalid_state", "not_found").forall(status =>
        r::hasMatch(rows, a => a.op == h::inspect and a.status == status)),
      r::hasMatch(rows, a => a.op == r::receiptLookup and a.status == "invalid_state"),
      r::hasMatch(rows, a => a.op == "txn_tag_get" and a.status == "not_found"),
      r::hasMatch(rows, a => a.op == "txn_push_receipt_get" and a.status == "ok") }
  }
  pure val controlsPass = r::controlsPass
}
