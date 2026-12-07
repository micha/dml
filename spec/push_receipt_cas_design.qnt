// Slice B design checkpoint: two receipt IDs, two exact intent identities,
// two live-head closures, one concurrent metadata writer and one pruning CAS.
// Strong ETags/atomic CAS and immutable validated typed content are assumed.
// Out-of-protocol deletion after preflight is not modeled. Pruning is NOT
// cancellation or a tombstone: IDs remain permanently caller-unique, and an
// in-flight/original same-tip push can recreate a deliberately removed receipt.
module push_receipt_cas_design {
  type Metadata = { receipts: str -> int, head: int, revision: int }
  type State = { meta: Metadata, captured: Metadata, phase: str,
    expected: int, writer: bool, unknown: bool, acknowledged: bool,
    missing: Set[int], sent: bool, op: str, before: Metadata,
    success: bool, failedPublication: bool }
  pure val initial: Metadata = { receipts: Map("a" -> 1, "b" -> 2), head: 2, revision: 0 }
  var s: State
  action init = s' = { meta: initial, captured: initial, phase: "start",
    expected: 1, writer: false, unknown: true, acknowledged: false,
    missing: Set(), sent: false, op: "init", before: initial,
    success: false, failedPublication: false }
  action inspect(expected: int): bool = all {
    s.phase == "start",
    s' = { ...s, phase: "captured", captured: s.meta, expected: expected,
      op: "inspect", before: s.meta, success: s.meta.receipts.get("a") != 0 }
  }
  action writer(replaceSelected: bool): bool = all {
    not(s.writer), s.phase != "done",
    s' = { ...s, writer: true, op: "writer", before: s.meta,
      meta: { ...s.meta, revision: s.meta.revision + 1,
        receipts: s.meta.receipts.set(if (replaceSelected) "a" else "b", 2) } }
  }
  action prune(lostReply: bool): bool = {
    val ok = s.captured.receipts.get("a") == s.expected and
      s.meta.revision == s.captured.revision
    all { s.phase == "captured",
      s' = { ...s, phase: "done", op: "prune", before: s.meta, success: ok,
        unknown: lostReply,
        meta: if (ok) { ...s.meta, receipts: s.meta.receipts.set("a", 0),
          revision: s.meta.revision + 1 } else s.meta }
    }
  }
  action repeatPrune = all {
    s.phase == "done", s.op != "repeat",
    // Re-read first: absence is NOT_FOUND, not a claimed second deletion.
    s' = { ...s, op: "repeat", before: s.meta, success: false }
  }
  action recover = all {
    s.unknown, not(s.acknowledged),
    s' = { ...s, unknown: false, acknowledged: s.meta.receipts.get("a") == 1,
      op: "lookup", before: s.meta, success: s.meta.receipts.get("a") == 1 }
  }
  action retry = {
    // Original push guard expects absence: the live head has since advanced.
    // Existing exact receipt alone permits historical acknowledgement.
    val matches = s.meta.receipts.get("a") == 1
    all { s.phase == "done", s.op != "retry",
      s' = { ...s, op: "retry", before: s.meta, success: matches,
        acknowledged: s.acknowledged or matches }
    }
  }
  action damage(piece: int): bool = all {
    s.phase == "start", s.missing == Set(),
    s' = { ...s, missing: Set(piece), op: "damage", before: s.meta }
  }
  pure def identities(metadata: Metadata): Set[int] =
    Set("a", "b").map(id => metadata.receipts.get(id)).exclude(Set(0))
  action preflight = {
    val protected = Set(s.meta.head).union(identities(s.meta))
    val intact = protected.intersect(s.missing) == Set()
    all { s.phase == "done", not(s.sent), s.op != "preflight",
      s' = { ...s, op: "preflight", before: s.meta, success: intact, sent: intact }
    }
  }
  action step = any {
    nondet expected = Set(1, 2).oneOf()
    inspect(expected),
    nondet replace = Set(false, true).oneOf()
    writer(replace),
    nondet lost = Set(false, true).oneOf()
    prune(lost),
    repeatPrune, recover, retry,
    nondet piece = Set(1, 2).oneOf()
    damage(piece),
    preflight,
    s' = s,
  }
  val exactDelete = s.op != "prune" or not(s.success) or
    (s.before.receipts.get("a") == s.expected and s.meta.receipts.get("a") == 0)
  val preserveConcurrent = s.op != "prune" or
    (s.meta.receipts.get("b") == s.before.receipts.get("b") and s.meta.head == s.before.head and
      (s.success or s.meta == s.before))
  val readOnlyRecovery = not(Set("lookup", "repeat", "retry", "inspect").contains(s.op)) or s.meta == s.before
  val neverInferFailure = not(s.failedPublication)
  val liveHeadNoRepair = not(s.sent) or not(s.missing.contains(s.meta.head))
  val retainedReceiptNoRepair = not(s.sent) or
    identities(s.meta).intersect(s.missing) == Set()
  invariant safety = exactDelete and preserveConcurrent and readOnlyRecovery and
    neverInferFailure and liveHeadNoRepair and retainedReceiptNoRepair
  observation metadataReclaimed = s.op == "prune" and s.success and s.meta.receipts.get("a") == 0
  observation unrelatedCASConflict = s.op == "prune" and s.writer and not(s.success)
  observation exactCollisionRejected = s.op == "prune" and s.expected == 2 and not(s.writer) and not(s.success)
  observation unknownRecovered = s.op == "lookup" and s.acknowledged
  observation unknownAfterPruneAbsent = s.op == "lookup" and s.meta.receipts.get("a") == 0 and not(s.acknowledged)
  observation historicalPinReleased = s.op == "preflight" and s.sent and s.missing.contains(1)
  observation liveDamageRejected = s.op == "preflight" and not(s.sent) and s.missing.contains(2)
  action badGuard = s' = { ...s, op: "prune", before: s.meta, success: true, expected: 2,
    meta: { ...s.meta, receipts: s.meta.receipts.set("a", 0) } }
  action badOverwrite = s' = { ...s, op: "prune", before: s.meta, success: false,
    meta: { ...s.meta, receipts: s.meta.receipts.set("b", 0) } }
  action badRepair = s' = { ...s, op: "preflight", before: s.meta, sent: true, missing: Set(2) }
  action badAbsence = s' = { ...s, failedPublication: true }
}
