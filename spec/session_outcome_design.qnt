// M21 finite preimplementation design: at most two attempted publication
// requests, aggregate acknowledged/pending evidence, independent close/EOF/exit,
// one sticky failure bit and optional receipt lookup. Request/reply bytes,
// process scheduling and native storage atomicity are abstracted. Hosts report
// attempts BEFORE the first request write, even a partial/failed write. This
// checks safety only: no clock, child-reaping or liveness proof is claimed.
module session_outcome_design {
  type State = { attempts: int, reply: str, acknowledged: bool, pending: bool,
    closeAck: bool, eof: bool, exitOk: bool, failed: bool, closed: bool, receiptAbsent: bool,
    outcome: str, actual: str }
  var s: State
  action init = s' = { attempts: 0, reply: "none", acknowledged: false,
    pending: false, closeAck: false,
    eof: false, exitOk: false, failed: false, closed: false,
    receiptAbsent: false, outcome: "pending", actual: "pending" }

  action attempt = all {
    not(s.closed), not(s.pending), not(s.failed), not(s.closeAck),
    not(s.eof), not(s.exitOk), s.attempts < 2,
    s' = { ...s, attempts: s.attempts + 1, reply: "none", pending: true }
  }
  action framed(reply: str): bool = all {
    not(s.closed), not(s.failed), not(s.closeAck), not(s.eof), not(s.exitOk), s.pending,
    s' = { ...s, reply: reply, pending: false,
      acknowledged: s.acknowledged or reply == "ack" }
  }
  action ackClose = all { not(s.closed), not(s.failed), not(s.pending),
    not(s.eof), not(s.exitOk), s' = { ...s, closeAck: true } }
  action observeEof = all { not(s.closed), not(s.eof),
    s' = { ...s, eof: true, failed: s.failed or not(s.closeAck) } }
  action observeExit = all { not(s.closed), not(s.exitOk), s' = { ...s, exitOk: true } }
  // Framing, partial request/reply, noise, nonzero exit, timeout, interrupted
  // pipe/wait and cancellation share conservative outcome precedence.
  action failure = all { not(s.closed), s' = { ...s, failed: true } }
  action absentReceipt = all { not(s.closed), s' = { ...s, receiptAbsent: true } }
  pure def decision(state: State): str =
    if (state.attempts == 0) "not_attempted"
    else if (state.failed or not(state.closeAck and state.eof and state.exitOk)
      or state.pending) "unknown"
    else if (state.acknowledged) "acknowledged" else "rejected"
  action finish(ignoreClose: bool, clearFailure: bool, inferRejection: bool): bool = {
    val expected = decision(s)
    val altered = { ...s,
      closeAck: s.closeAck or ignoreClose, eof: s.eof or ignoreClose,
      exitOk: s.exitOk or ignoreClose,
      failed: s.failed and not(clearFailure) }
    all { not(s.closed), s' = { ...s, closed: true,
      outcome: expected, actual: if (inferRejection and s.receiptAbsent and s.attempts > 0)
        "rejected" else decision(altered) } }
  }
  action advance = any { attempt, framed("ack"), framed("reject"),
    ackClose, observeEof, observeExit, failure, absentReceipt }
  action step = any { advance, finish(false, false, false), s' = s }
  action badEarlyDecision = any { advance, finish(true, false, false), s' = s }
  action badClearUnknown = any { advance, finish(false, true, false), s' = s }
  action badAbsentReceipt = any { advance, finish(false, false, true), s' = s }
  val agreement = s.actual == s.outcome
  val finalDecision = not(s.closed) or s.outcome == decision(s)
  val noEarlyAck = not(s.closed and s.outcome == "acknowledged") or
    (s.attempts > 0 and s.acknowledged and not(s.pending) and s.closeAck and s.eof and s.exitOk and not(s.failed))
  val noEarlyRejection = not(s.closed and s.outcome == "rejected") or
    (s.attempts > 0 and not(s.acknowledged) and not(s.pending) and s.closeAck and s.eof and s.exitOk and not(s.failed))
  val safety = agreement and finalDecision and noEarlyAck and noEarlyRejection
  val cleanSuccess = s.closed and s.outcome == "acknowledged"
  val cleanRejection = s.closed and s.outcome == "rejected"
  val unknownAfterReply = s.closed and s.outcome == "unknown" and s.reply != "none"
  val timeoutBeforeWrite = s.closed and s.failed and s.outcome == "not_attempted"
  val absentIsNotRejection = s.closed and s.receiptAbsent and s.outcome == "unknown"
}
