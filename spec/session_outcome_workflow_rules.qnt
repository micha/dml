module session_outcome_workflow_rules {
  type Attempt = { transport: str, mode: str, status: str, attempted: bool,
    finalized: bool, uncertain: bool, outcome: str, failure: str,
    reaped: bool, pipesClosed: bool, timerStopped: bool, waitCalls: int, partialSent: bool,
    expired: bool, elapsedMs: int, cleanupRecorded: bool }
  type Observation = { attempts: List[Attempt] }
  pure val modes = List("success", "reject", "terminal-reject", "success-close-eof", "success-close-noise",
    "success-close-exit", "success-close-partial", "reject-close-eof", "reject-close-noise",
    "reject-close-exit", "reject-close-partial", "partial-reply", "partial-request",
    "failed-write", "interrupted-write", "interrupted-wait", "failed-wait",
    "timeout-before", "timeout-after", "cancel-before", "cancel-after", "invalid-local",
    "allocation-before", "allocation-after", "allocation-after-ack", "close-pipe", "cleanup-interrupted-wait",
    "partial-reply-close-failure", "reject-close-pipe")
  pure def verdict(a: Attempt): str = {
    val clean = Set("success", "reject", "terminal-reject").contains(a.mode)
    val before = Set("timeout-before", "cancel-before", "invalid-local", "allocation-before").contains(a.mode)
    val expectedOutcome = if (before) "not_attempted" else if (not(clean)) "unknown"
      else if (a.mode == "success") "acknowledged" else "rejected"
    val expectedStatus = if (a.mode == "success") "ok" else if (clean) "invalid_state"
      else if (before) "transport_error" else "outcome_unknown"
    val expectedFailure = if (clean) "ok"
      else if (Set("cancel-before", "cancel-after").contains(a.mode)) "cancelled"
      else if (Set("success-close-eof", "success-close-noise", "success-close-partial",
        "reject-close-eof", "reject-close-noise", "reject-close-partial", "partial-reply", "invalid-local",
        "partial-reply-close-failure").contains(a.mode)) "protocol_error"
      else "transport_error"
    if (a.status != expectedStatus) "status"
    else if (a.outcome != expectedOutcome) "outcome"
    else if (a.failure != expectedFailure) "failure"
    else if (a.attempted == before) "first-write"
    else if (a.uncertain != (not(clean) and not(before))) "sticky-uncertainty"
    else if (not(a.finalized)) "not-finalized"
    else if (not(a.reaped and a.pipesClosed and a.timerStopped)) "resource-cleanup"
    else if (Set("interrupted-wait", "failed-wait", "cleanup-interrupted-wait").contains(a.mode) and a.waitCalls < 2) "wait-not-retried-for-reaping"
    else if (a.expired != Set("timeout-before", "timeout-after").contains(a.mode)) "deadline-not-exercised"
    else if (a.expired and a.elapsedMs >= 10000) "deadline-not-bounded"
    else if (a.cleanupRecorded != Set("close-pipe", "cleanup-interrupted-wait", "partial-reply-close-failure", "reject-close-pipe").contains(a.mode)) "secondary-cleanup-diagnostic"
    else if (a.partialSent != (a.mode == "partial-request")) "partial-request-not-exercised"
    else "pass"
  }
  pure def historyVerdicts(o: Observation): List[str] =
    if (o.attempts.length() != 2 * modes.length()) List("missing-history")
    else range(0, 2 * modes.length()).foldl(List(), (out, i) =>
      out.append(if (o.attempts[i].mode != modes[i % modes.length()] or
        o.attempts[i].transport != (if (i < modes.length()) "ssh" else "adapter"))
        "wrong-request" else verdict(o.attempts[i])))
  pure def verdictAccepted(v: str): bool = v == "pass"
  pure def coveragePass(e: List[Observation], v: List[List[str]]): bool =
    e.length() == 1 and v.length() == 1 and e[0].attempts.length() == 2 * modes.length()
  pure val control: Attempt = { transport: "ssh", mode: "success", status: "ok",
    attempted: true, finalized: true, uncertain: false, outcome: "acknowledged", failure: "ok",
    reaped: true, pipesClosed: true, timerStopped: true, waitCalls: 0, partialSent: false,
    expired: false, elapsedMs: 1, cleanupRecorded: false }
  pure val controlsPass = verdict(control) == "pass"
    and verdict({ ...control, outcome: "unknown" }) != "pass"
    and verdict({ ...control, reaped: false }) != "pass"
    and verdict({ ...control, pipesClosed: false }) != "pass"
    and verdict({ ...control, timerStopped: false }) != "pass"
    and verdict({ ...control, finalized: false }) != "pass"
    and verdict({ ...control, uncertain: true }) != "pass"
    and verdict({ ...control, attempted: false }) != "pass"
    and verdict({ ...control, mode: "success-close-exit", status: "outcome_unknown",
      outcome: "unknown", uncertain: true, failure: "transport_error" }) == "pass"
    and verdict({ ...control, mode: "reject-close-exit", status: "invalid_state",
      outcome: "rejected", failure: "transport_error" }) != "pass"
}
