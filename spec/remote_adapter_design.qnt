// Executable adapter ordering design, before implementation. Finite bounds:
// two modes, one head, one immutable candidate (1), two distinct COMPLETE intents
// (identity includes target/profile/ref/guard/root/stream/manifest/operation ID),
// batches of 0..3 items with negotiated bound 2. Full checksum/native closure
// verification is abstracted as verified=true. Trusted immutable store writers
// do not delete or overwrite accepted objects. No automatic publication retry.
// A sent publication may commit before EOF/crash/timeout/protocol failure;
// explicit lookup uses durable exact receipts, not the present head or payload.
module remote_adapter_design {
  type State = { mode: str, phase: str, negotiated: bool, staged: bool,
    head: int, receipt: int, sent: bool, committed: bool, fault: str,
    result: str, local: int, verified: bool, lookupIntent: int,
    recovered: int, batchAccepted: bool, batchSize: int }
  var s: State
  pure val initial: State = { mode: "repository", phase: "handshake",
    negotiated: false, staged: false, head: 0, receipt: 0, sent: false,
    committed: false, fault: "none", result: "none", local: 0,
    verified: false, lookupIntent: 0, recovered: 0,
    batchAccepted: false, batchSize: 0 }
  action init = all {
    nondet mode = Set("repository", "cas-store").oneOf()
    s' = { ...initial, mode: mode }
  }
  action handshake(valid: bool): bool = all {
    s.phase == "handshake",
    s' = { ...s, negotiated: valid, phase: if (valid) "ready" else "done",
      result: if (valid) "none" else "protocol_error" }
  }
  action batch(n: int): bool = all {
    s.phase == "ready", not(s.batchAccepted),
    s' = { ...s, batchSize: n, batchAccepted: n > 0 and n <= 2,
      phase: if (n > 0 and n <= 2) "ready" else "done",
      result: if (n > 0 and n <= 2) "none" else "protocol_error" }
  }
  action stagingPut = all {
    s.phase == "ready", s.negotiated,
    s' = { ...s, staged: true, phase: "staged" }
  }
  action sendPublication = all {
    s.phase == "staged", s.negotiated,
    // publish(intent) or cas_metadata(expected_etag, bytes), never retried.
    s' = { ...s, sent: true, phase: "pending" }
  }
  action publication(accept: bool): bool = all {
    s.phase == "pending",
    s' = if (accept) { ...s, head: 1, receipt: 1, committed: true, phase: "reply" }
      else { ...s, phase: "closing", result: "conflict" }
  }
  action acknowledge = all {
    s.phase == "reply", s' = { ...s, phase: "closing", result: "ok" }
  }
  action cleanClose = all {
    s.phase == "closing", s' = { ...s, phase: "done" }
  }
  action interrupt(fault: str): bool = all {
    s.phase != "done", s.phase != "lookup",
    s' = { ...s, phase: "done", fault: fault,
      result: if (s.sent) "outcome_unknown" else "transport_error" }
  }
  // A NEW clean session handshakes before explicit metadata-only lookup.
  action beginLookup(intent: int): bool = all {
    s.phase == "done", s.lookupIntent == 0,
    s' = { ...s, phase: "lookup", lookupIntent: intent }
  }
  action lookup = all {
    s.phase == "lookup",
    s' = { ...s, phase: "done",
      recovered: if (s.receipt == s.lookupIntent) s.receipt else 0,
      result: if (s.receipt == 0) "not_found"
        else if (s.receipt == s.lookupIntent) "historical_ack" else "invalid_state" }
  }
  // valid abstracts complete local digest + native closure verification and
  // guarded atomic tracking receive AFTER a clean adapter session has ended.
  action fetch(valid: bool): bool = all {
    s.phase == "ready",
    s' = { ...s, phase: "done", verified: valid,
      local: if (valid) 1 else 0, result: if (valid) "ok" else "integrity_error" }
  }
  action step = any {
    nondet valid = Set(false, true).oneOf()
    handshake(valid),
    nondet n = Set(0, 1, 2, 3).oneOf()
    batch(n), stagingPut, sendPublication,
    nondet accept = Set(false, true).oneOf()
    publication(accept), acknowledge, cleanClose,
    nondet fault = Set("EOF", "crash", "timeout", "malformed", "nonzero").oneOf()
    interrupt(fault),
    nondet intent = Set(1, 2).oneOf()
    beginLookup(intent), lookup,
    nondet valid = Set(false, true).oneOf()
    fetch(valid), s' = s,
  }
  val noMutationBeforeHandshake = s.negotiated or
    (not(s.staged) and s.head == 0 and s.receipt == 0 and not(s.sent))
  val atomicPublishOrNoChange = s.head == s.receipt and
    (s.head == 0 or (s.negotiated and s.staged and s.sent and s.committed))
  // A lookup may replace the last reported status, but not erase the ambiguity
  // of the interrupted submission. An absent receipt never proves failure.
  val postPublishCrashIsUnknown = not(s.sent) or s.fault == "none" or
    s.lookupIntent != 0 or s.result == "outcome_unknown"
  val fetchNeverCorruptsLocal = s.local == 0 or s.verified
  val exactReceiptRecovery = s.recovered == 0 or
    (s.recovered == s.receipt and s.lookupIntent == s.receipt and s.result == "historical_ack")
  val boundedBatch = not(s.batchAccepted) or (s.batchSize > 0 and s.batchSize <= 2)
  val safety = noMutationBeforeHandshake and atomicPublishOrNoChange and
    postPublishCrashIsUnknown and fetchNeverCorruptsLocal and exactReceiptRecovery and boundedBatch
  val repositoryRecovered = s.mode == "repository" and s.recovered == 1 and s.fault != "none"
  val casRecovered = s.mode == "cas-store" and s.recovered == 1 and s.fault != "none"
  val ambiguousUncommitted = s.sent and s.head == 0 and s.result == "outcome_unknown"
  val collisionRejected = s.receipt == 1 and s.lookupIntent == 2 and s.result == "invalid_state"
  val fetchRejected = s.result == "integrity_error" and s.local == 0

  // Independently runnable negative controls, each breaks its named invariant.
  action badHandshake = s' = { ...initial, staged: true }
  action badAtomic = s' = { ...initial, negotiated: true, head: 1 }
  action badUnknown = s' = { ...initial, negotiated: true, staged: true,
    sent: true, fault: "EOF", result: "transport_error" }
  action badFetch = s' = { ...initial, local: 1 }
  action badReceipt = s' = { ...initial, lookupIntent: 2, receipt: 1,
    recovered: 1, result: "historical_ack" }
  action badBatch = s' = { ...initial, batchAccepted: true, batchSize: 3 }
}
