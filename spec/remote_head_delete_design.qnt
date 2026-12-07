// Slice D1 MODEL FIRST: two heads (a selected, b unrelated), three immutable
// closures, two retained receipts, one publisher, one receipt pruner, one fetch,
// and one explicit guarded delete. Modes: atomic native transaction or original-
// ETag metadata CAS. Strong ETags, atomic writes and trusted immutable storage
// are assumed. No automatic retry, tombstone, object deletion or cancellation.
// Network failure is possible before/after commit and even after framed reject.
// The exact ID guard is not a generation/ABA guard; deletion creates no receipt.
// All-published head/receipt preflight pins apply ONLY to CAS metadata. Native
// receipts are not graph-retention roots; native GC is outside this model.
module remote_head_delete_design {
  type Metadata = { heads: str -> int, receipts: str -> int, revision: int }
  type State = { mode: str, meta: Metadata, captured: Metadata, phase: str,
    expected: int, supported: bool, attempts: int, result: str, committed: bool,
    publisher: bool, pruner: bool, fetch: int, selected: int, tracking: int,
    localHead: int, objects: Set[int], missing: Set[int], checked: bool,
    preflightSent: bool, protected: Set[int], op: str, before: Metadata,
    beforeTracking: int, fault: bool }
  pure val initial: Metadata = { heads: Map("a" -> 1, "b" -> 3),
    receipts: Map("first" -> 1, "neighbor" -> 3), revision: 0 }
  var s: State
  action init = all {
    nondet mode = Set("native", "cas").oneOf()
    nondet present = Set(false, true).oneOf()
    val metadata = { ...initial, heads: initial.heads.set("a", if (present) 1 else 0) }
    s' = { mode: mode, meta: metadata, captured: metadata, phase: "start",
      expected: 1, supported: true, attempts: 0, result: "none", committed: false,
      publisher: false, pruner: false, fetch: 0, selected: 0, tracking: 0,
      localHead: 3, objects: Set(1, 2, 3), missing: Set(), checked: false,
      preflightSent: false, protected: Set(), op: "init", before: metadata,
      beforeTracking: 0, fault: false }
  }
  action capture(expected: int, supported: bool): bool = all {
    s.phase == "start",
    s' = { ...s, captured: s.meta, expected: expected, supported: supported,
      phase: if (not(supported)) "done" else if (s.mode == "native") "ready"
        else if (s.meta.heads.get("a") != expected) "closing" else "ready",
      result: if (not(supported)) "unsupported_profile" else if (s.mode == "native") "none"
        else if (s.meta.heads.get("a") == 0) "not_found"
        else if (s.meta.heads.get("a") != expected) "invalid_state" else "none",
      op: "capture", before: s.meta, beforeTracking: s.tracking }
  }
  action send = all {
    s.phase == "ready", s.attempts == 0,
    s' = { ...s, phase: "pending", attempts: 1, op: "send",
      before: s.meta, beforeTracking: s.tracking }
  }
  action delete = {
    val root = s.meta.heads.get("a")
    val success = root == s.expected and
      (s.mode == "native" or s.meta.revision == s.captured.revision)
    all { s.phase == "pending",
      s' = { ...s, phase: "closing", committed: success, op: "delete",
        before: s.meta, beforeTracking: s.tracking,
        meta: if (success) { ...s.meta, heads: s.meta.heads.set("a", 0),
          revision: s.meta.revision + 1 } else s.meta,
        result: if (success) "ok" else if (root == 0) "not_found"
          else if (root != s.expected) "invalid_state" else "conflict" }
    }
  }
  action close = all {
    s.phase == "closing",
    s' = { ...s, phase: "done", op: "close", before: s.meta,
      beforeTracking: s.tracking }
  }
  action interrupt = all {
    s.phase != "done",
    s' = { ...s, phase: "done", fault: true, op: "interrupt", before: s.meta,
      beforeTracking: s.tracking,
      result: if (s.attempts == 1) "outcome_unknown" else "transport_error" }
  }
  action publish(sameHead: bool): bool = {
    val accepted = not(sameHead) or s.meta.heads.get("a") == 1
    all { not(s.publisher),
      s' = { ...s, publisher: true, op: "publish", before: s.meta,
        beforeTracking: s.tracking,
        meta: if (accepted) { ...s.meta,
          heads: s.meta.heads.set(if (sameHead) "a" else "b", 2),
          receipts: s.meta.receipts.set("neighbor", 2),
          revision: s.meta.revision + 1 } else s.meta }
    }
  }
  action prune = all {
    not(s.pruner),
    s' = { ...s, pruner: true, op: "prune", before: s.meta,
      beforeTracking: s.tracking,
      meta: { ...s.meta, receipts: s.meta.receipts.set("first", 0),
        revision: s.meta.revision + 1 } }
  }
  action selectFetch = all {
    s.fetch == 0,
    s' = { ...s, fetch: 1, selected: s.meta.heads.get("a"), op: "select",
      before: s.meta, beforeTracking: s.tracking }
  }
  action receive = all {
    s.fetch == 1,
    // Fetch selected immutable content, not the subsequently observed head.
    s' = { ...s, fetch: 2,
      tracking: if (s.selected == 0) s.tracking else s.selected, op: "receive",
      before: s.meta, beforeTracking: s.tracking }
  }
  action damage(piece: int): bool = all {
    s.missing == Set(), not(s.checked),
    s' = { ...s, missing: Set(piece), op: "damage", before: s.meta,
      beforeTracking: s.tracking }
  }
  pure def pins(meta: Metadata): Set[int] =
    Set("a", "b").map(name => meta.heads.get(name)).union(
      Set("first", "neighbor").map(name => meta.receipts.get(name))).exclude(Set(0))
  action preflight = {
    val protected = pins(s.meta)
    all { s.mode == "cas", s.phase == "done", not(s.checked),
      s' = { ...s, checked: true, protected: protected,
        preflightSent: protected.intersect(s.missing) == Set(), op: "preflight",
        before: s.meta, beforeTracking: s.tracking }
    }
  }
  action step = any {
    nondet expected = Set(1, 2).oneOf()
    nondet supported = Set(false, true).oneOf()
    capture(expected, supported), send, delete, close, interrupt,
    nondet sameHead = Set(false, true).oneOf()
    publish(sameHead), prune, selectFetch, receive,
    nondet piece = Set(1, 2, 3).oneOf()
    damage(piece), preflight, s' = s,
  }
  val guarded = s.op != "delete" or not(s.committed) or
    (s.before.heads.get("a") == s.expected and s.meta.heads.get("a") == 0)
  val isolatedDelete = s.op != "delete" or
    (s.meta.heads.get("b") == s.before.heads.get("b") and
      s.meta.receipts == s.before.receipts and
      (s.committed or s.meta == s.before))
  val originalETag = s.op != "delete" or not(s.committed) or s.mode != "cas" or
    s.before.revision == s.captured.revision
  val noRetry = s.attempts <= 1
  val explicitCapability = s.supported or s.attempts == 0
  val localIsolation = s.localHead == 3 and (s.op == "receive" or s.tracking == s.beforeTracking)
  val immutablePreserved = s.objects == Set(1, 2, 3)
  val unknownAfterSend = not(s.fault) or s.attempts == 0 or s.result == "outcome_unknown"
  val selectedFetch = s.fetch != 2 or s.tracking == s.selected
  val retainedPins = not(s.preflightSent) or s.protected.intersect(s.missing) == Set()
  invariant safety = guarded and isolatedDelete and originalETag and noRetry and explicitCapability and
    localIsolation and immutablePreserved and unknownAfterSend and selectedFetch and retainedPins
  observation deleted = s.committed and s.phase == "done" and s.result == "ok"
  observation staleRejected = s.phase == "done" and s.result == "invalid_state"
  observation absentRejected = s.phase == "done" and s.result == "not_found"
  observation unrelatedConflict = s.phase == "done" and s.result == "conflict"
  observation unknownCommitted = s.committed and s.result == "outcome_unknown"
  observation unknownUncommitted = not(s.committed) and s.result == "outcome_unknown"
  observation fetchSurvivesDelete = s.committed and s.fetch == 2 and s.tracking == 1
  observation retainedReceiptBlocksRepair = s.checked and not(s.preflightSent) and
    s.meta.heads.get("a") == 0 and s.meta.receipts.get("first") == 1 and s.missing == Set(1)
  observation lastPinReleased = s.checked and s.preflightSent and s.committed and
    s.pruner and s.missing == Set(1)
  observation oldPeerRejected = s.result == "unsupported_profile" and s.attempts == 0

  // Each intentional mutation must produce a TLC counterexample.
  action badBlindDelete = s' = { ...s, op: "delete", committed: true, expected: 2,
    before: s.meta, meta: { ...s.meta, heads: s.meta.heads.set("a", 0) } }
  action badOverwrite = s' = { ...s, op: "delete", before: s.meta,
    meta: { ...s.meta, receipts: s.meta.receipts.set("first", 0) } }
  action badLostCAS = s' = { ...s, mode: "cas", op: "delete", committed: true,
    expected: 1, before: initial, captured: { ...initial, revision: 1 },
    meta: { ...initial, heads: initial.heads.set("a", 0) } }
  action badRetry = s' = { ...s, attempts: 2 }
  action badKnownFailure = s' = { ...s, fault: true, attempts: 1, result: "transport_error" }
  action badTracking = s' = { ...s, op: "delete", tracking: 2, beforeTracking: 0 }
  action badObjectDeletion = s' = { ...s, objects: Set(2, 3) }
  action badRepair = s' = { ...s, preflightSent: true, protected: Set(1), missing: Set(1) }
}
