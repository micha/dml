// Independent fixed expectations. The runner reports, never decides outcomes.
module sync_outcome_core_rules {
  type Attempt = { op: str, status: str, attempted: bool, finalized: bool,
    uncertain: bool, outcome: str, failure: str }
  type Observation = { name: str, implementation: str, attempts: List[Attempt] }
  pure val clean = Set("clean_ack", "clean_reject", "read_clean", "terminal_reject",
    "mixed", "mapped_ack", "mapped_reject", "cas_false", "invalid")
  pure val baseNames = clean.union(Set("no_reply", "mapped_uncertain", "mapped_read_uncertain", "early_eof"))
  pure val byFault = Map(
    "eof" -> Set("prewrite_eof", "partial_request_eof", "early_ack_eof", "early_reject_eof"),
    "exit_failed" -> Set("prewrite_exit_failed", "partial_request_exit_failed", "early_ack_exit_failed", "early_reject_exit_failed"),
    "transport" -> Set("prewrite_transport", "partial_request_transport", "early_ack_transport", "early_reject_transport"),
    "framing" -> Set("prewrite_framing", "partial_request_framing", "early_ack_framing", "early_reject_framing"),
    "timeout" -> Set("prewrite_timeout", "partial_request_timeout", "early_ack_timeout", "early_reject_timeout"),
    "cancel" -> Set("prewrite_cancel", "partial_request_cancel", "early_ack_cancel", "early_reject_cancel"),
    "noise" -> Set("prewrite_noise", "partial_request_noise", "early_ack_noise", "early_reject_noise"),
    "close_failed" -> Set("prewrite_close_failed", "partial_request_close_failed", "early_ack_close_failed", "early_reject_close_failed"))
  pure val names = byFault.keys().fold(baseNames, (out, f) => out.union(byFault.get(f)))
  pure def faultNames(f: str): Set[str] = byFault.get(f)
  pure val beforeWrite = Set("prewrite_eof", "prewrite_exit_failed", "prewrite_transport", "prewrite_framing",
    "prewrite_timeout", "prewrite_cancel", "prewrite_noise", "prewrite_close_failed", "read_clean", "mapped_read_uncertain")
  pure def expectedOutcome(name: str): str =
    if (beforeWrite.contains(name)) "not_attempted"
    else if (Set("clean_reject", "terminal_reject", "mapped_reject", "cas_false").contains(name)) "rejected"
    else if (clean.contains(name)) "acknowledged" else "unknown"
  pure def expectedFailure(name: str): str =
    if (clean.contains(name)) "ok"
    else if (faultNames("framing").union(faultNames("noise")).contains(name)) "protocol_error"
    else if (faultNames("cancel").contains(name)) "cancelled" else "transport_error"
  pure def expectedStatus(name: str, index: int): str =
    if (name == "invalid" and Set(1, 2, 3, 4, 6, 13, 14).contains(index)) "invalid_argument" else "ok"
  pure def accepted(o: Observation, index: int): bool = {
    val a = o.attempts[index]
    all { a.status == expectedStatus(o.name, index),
      if (a.op == "inspect") all {
        a.attempted == not(beforeWrite.contains(o.name)), a.finalized,
        a.uncertain == (expectedOutcome(o.name) == "unknown"),
        a.outcome == expectedOutcome(o.name), a.failure == expectedFailure(o.name)
      } else all { not(a.attempted), not(a.finalized), not(a.uncertain), a.outcome == "", a.failure == "" }
    }
  }
  pure def historyVerdicts(o: Observation): List[str] = o.attempts.foldl(List(), (out, a) =>
    out.append(if (accepted(o, out.length())) "pass" else "session_outcome_contract"))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool = all {
    e.length() == names.size() * 2, v.length() == e.length(),
    names.forall(name => Set("native", "python").forall(implementation =>
      e.select(o => o.name == name and o.implementation == implementation).length() == 1)),
    e.indices().forall(i => {
      val steps = e[i].attempts
      steps.length() >= 5 and steps[0].op == "create" and
        steps[steps.length() - 2].op == "inspect" and steps[steps.length() - 1].op == "destroy"
    })
  }
  pure val control: Observation = { name: "early_reject_eof", implementation: "native",
    attempts: List({ op: "inspect", status: "ok", attempted: true, finalized: true,
      uncertain: true, outcome: "unknown", failure: "transport_error" }) }
  pure val controlsPass = accepted(control, 0) and not(accepted({ ...control,
    attempts: List({ ...control.attempts[0], outcome: "rejected", uncertain: false }) }, 0)) and
    not(accepted({ ...control, attempts: List({ ...control.attempts[0], outcome: "acknowledged" }) }, 0))
}
