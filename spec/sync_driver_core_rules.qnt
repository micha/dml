// Independent action ordering/closure expectations; observations are not verdicts.
module sync_driver_core_rules {
  type Attempt = { op: str, status: str, kind: str, sequence: int, count: int,
    attempted: bool, acknowledged: bool, failure: str }
  type Observation = { name: str, implementation: str, attempts: List[Attempt] }
  pure val receipts = Set("receipt_repo", "receipt_cas")
  pure val cancellations = Set("cancel_repo", "cancel_cas")
  pure val wrongModes = Set("wrong_mode_repo", "wrong_mode_cas")
  pure val names = receipts.union(cancellations).union(wrongModes).union(Set("original_snapshot", "select_repo", "select_cas"))
  pure def kinds(name: str): List[str] =
    if (receipts.contains(name)) List("negotiate", "lookup", "close", "local_ready", "done")
    else if (cancellations.contains(name)) List("negotiate", "close", "done")
    else if (wrongModes.contains(name)) List("negotiate", "lookup", "close", "local_ready")
    else if (name == "original_snapshot") List("negotiate", "lookup", "snapshot", "preflight", "validate_retained", "close", "done")
    else if (name == "select_repo") List("negotiate", "select", "close", "local_ready", "done")
    else List("negotiate", "snapshot", "select", "close", "local_ready", "done")
  pure def status(name: str, index: int): str =
    if (receipts.contains(name) and Set(6,7).contains(index)) "invalid_argument"
    else if (wrongModes.contains(name) and index == 2) "unsupported_profile"
    else if (wrongModes.contains(name) and index == 3) "invalid_argument"
    else if (name == "original_snapshot" and index == 8) "invalid_argument"
    else "ok"
  pure def accepted(o: Observation, index: int): bool = {
    val a = o.attempts[index]
    val closes = Set("close", "done").contains(a.kind)
    val failure = if (closes and cancellations.contains(o.name)) "cancelled"
      else if (closes and o.name == "original_snapshot") "transport_error" else "ok"
    all {
      a.status == status(o.name, index), not(a.attempted), a.count == 0,
      if (a.op == "next") all {
        a.sequence >= 1, a.sequence <= kinds(o.name).length(),
        a.kind == kinds(o.name)[a.sequence-1], a.failure == failure,
        a.acknowledged == (Set("local_ready", "done").contains(a.kind) and
          (receipts.contains(o.name) or wrongModes.contains(o.name)))
      } else all { a.kind == "", a.sequence == 0, a.failure == "", not(a.acknowledged) }
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(o, out.length())) "pass" else "sync_driver_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = all {
    e.length() == names.size()*2, v.length() == e.length(),
    names.forall(name => Set("native", "python").forall(implementation =>
      e.select(o => o.name == name and o.implementation == implementation).length() == 1)),
    e.indices().forall(i => e[i].attempts.select(a => a.op == "next").length() == kinds(e[i].name).length())
  }
  pure val control: Observation = { name: "select_repo", implementation: "native",
    attempts: List({ op: "next", status: "ok", kind: "select", sequence: 2, count: 0,
      attempted: false, acknowledged: false, failure: "ok" }) }
  pure val controlsPass = accepted(control, 0) and not(accepted({ ...control,
    attempts: List({ ...control.attempts[0], kind: "stage" }) }, 0)) and
    not(accepted({ ...control, attempts: List({ ...control.attempts[0], acknowledged: true }) }, 0))
}
