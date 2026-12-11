// M2 MODEL FIRST. One head, one tag, two operation IDs, two exact commit IDs,
// clocks 10/20, TTL disabled/5/10 seconds. Abstract atomic native transaction or
// original-ETag CAS; structural validation is represented by damaged/ff flags.
// Immutable closure validation is assumed complete before publication. A lost
// reply is recovered only by a retained exact-intent receipt, never by ref tip.
// Epochs do not wrap; subtraction is guarded. No liveness or wall-clock claim.
module force_push_and_receipt_expiry_design {
  type Receipt = { force: bool, tag: bool, expected: int, root: int, created: int }
  type State = { phase: str, head: int, tag: int, receipts: str -> Receipt,
    before: str -> Receipt, oldHead: int, expected: int, force: bool, isTag: bool,
    ff: bool, damaged: bool, supported: bool, ttl: int, now: int, cutoff: int,
    result: str, committed: bool, lost: bool, op: str, revision: int,
    captured: int, cas: bool, retryForce: bool, retryStamp: int, deleted: bool }
  pure val old: Receipt = { force: false, tag: false, expected: 0, root: 1, created: 10 }
  pure def intent(force: bool, tag: bool, expected: int): Receipt =
    { force: force, tag: tag, expected: expected, root: 2, created: 20 }
  pure def same(a: Receipt, b: Receipt): bool = a.force == b.force and
    a.tag == b.tag and a.expected == b.expected and a.root == b.root
  pure def expired(r: Receipt, now: int, ttl: int): bool =
    ttl > 0 and now > ttl and r.created < now - ttl
  pure def at(rs: str -> Receipt, name: str): Receipt = if (rs.keys().contains(name)) rs.get(name) else old
  pure def without(rs: str -> Receipt, name: str): str -> Receipt = rs.keys().exclude(Set(name)).mapBy(k => rs.get(k))
  pure def keepTTL(rs: str -> Receipt, now: int, ttl: int): str -> Receipt =
    rs.keys().filter(k => not(expired(rs.get(k), now, ttl))).mapBy(k => rs.get(k))
  pure def keepAge(rs: str -> Receipt, cutoff: int): str -> Receipt =
    rs.keys().filter(k => rs.get(k).created > cutoff).mapBy(k => rs.get(k))
  var s: State
  action init = all {
    nondet force = Set(false, true).oneOf()
    nondet tag = Set(false, true).oneOf()
    nondet expected = Set(0, 1, 2).oneOf()
    nondet ff = Set(false, true).oneOf()
    nondet damaged = Set(false, true).oneOf()
    nondet supported = Set(false, true).oneOf()
    nondet ttl = Set(0, 5, 10).oneOf()
    nondet cas = Set(false, true).oneOf()
    s' = { phase: "ready", head: 1, tag: 0, receipts: Map("old" -> old),
      before: Map("old" -> old), oldHead: 1, expected: expected, force: force,
      isTag: tag, ff: ff, damaged: damaged, supported: supported, ttl: ttl,
      now: 20, cutoff: 0, result: "none", committed: false, lost: false,
      op: "init", revision: 0, captured: 0, cas: cas, retryForce: force, retryStamp: 20, deleted: false }
  }
  action race = all { s.phase == "ready", s.revision == 0,
    s' = { ...s, revision: 1, op: "race" } }
  action publish = {
    val valid = not(s.force) or (not(s.isTag) and s.expected != 0 and s.supported)
    val guarded = if (s.isTag) s.expected == 0 and s.tag == 0
      else s.expected == s.head
    val clean = s.isTag or (not(s.damaged) and (s.force or s.ff))
    val success = valid and guarded and clean and (not(s.cas) or s.revision == s.captured)
    val kept = keepTTL(s.receipts, s.now, s.ttl)
    all { s.phase == "ready",
      s' = { ...s, phase: "published", before: s.receipts, oldHead: s.head,
        op: "publish", committed: success, result: if (success) "ok" else "rejected",
        head: if (success and not(s.isTag)) 2 else s.head,
        tag: if (success and s.isTag) 2 else s.tag,
        receipts: if (success) kept.put("new", intent(s.force, s.isTag, s.expected)) else s.receipts } }
  }
  action loseReply = all { s.phase == "published", not(s.lost),
    s' = { ...s, lost: true, result: "outcome_unknown", op: "lose" } }
  action prune(cutoff: int): bool = all { s.phase == "published",
    s' = { ...s, phase: "pruned", before: s.receipts, cutoff: cutoff, op: "prune",
      receipts: keepAge(s.receipts, cutoff) } }
  action gc = all { s.phase == "published",
    s' = { ...s, phase: "pruned", before: s.receipts, op: "gc", now: 30,
      receipts: keepTTL(s.receipts, 30, s.ttl) } }
  action lookup(force: bool, stamp: int): bool = {
    val present = s.receipts.keys().contains("new")
    val matching = present and same(at(s.receipts, "new"),
      { ...intent(force, s.isTag, s.expected), created: stamp })
    all { Set("published", "pruned").contains(s.phase),
      s' = { ...s, phase: "done", retryForce: force, retryStamp: stamp, op: "lookup",
        result: if (matching) "ack" else if (present) "invalid_state" else "not_found" } }
  }
  action exactDelete(stamp: int): bool = {
    val actual = at(s.receipts, "new")
    val exact = s.receipts.keys().contains("new") and actual == { ...actual, created: stamp }
    all { s.phase == "published", s' = { ...s, phase: "pruned", before: s.receipts,
      op: "delete", cutoff: stamp, deleted: exact,
      receipts: if (exact) without(s.receipts, "new") else s.receipts } }
  }
  action step = any { race, publish, loseReply, gc,
    nondet cutoff = Set(9, 10, 20).oneOf()
    prune(cutoff),
    nondet force = Set(false, true).oneOf()
    nondet retryStamp = Set(19, 20).oneOf()
    lookup(force, retryStamp),
    nondet stamp = Set(19, 20).oneOf()
    exactDelete(stamp), s' = s }
  val guardedForce = not(s.committed) or not(s.force) or
    (not(s.isTag) and s.expected == s.oldHead and s.expected != 0 and s.supported)
  val exactLease = not(s.committed) or s.isTag or s.expected == s.oldHead
  val checkedStructure = not(s.committed) or s.isTag or (not(s.damaged) and (s.force or s.ff))
  val originalETag = not(s.committed) or not(s.cas) or s.revision == s.captured
  val atomicFailure = s.op != "publish" or s.committed or
    (s.head == s.oldHead and s.tag == 0 and s.receipts == s.before)
  val newReceiptRetained = s.op != "publish" or not(s.committed) or
    s.receipts.get("new").created == s.now
  val ttlExact = s.op != "gc" or s.receipts ==
    keepTTL(s.before, s.now, s.ttl)
  val publishTTL = s.op != "publish" or not(s.committed) or
    without(s.receipts, "new") == keepTTL(s.before, s.now, s.ttl)
  val ageExact = s.op != "prune" or s.receipts ==
    keepAge(s.before, s.cutoff)
  val exactToken = s.op != "delete" or (s.deleted ==
    (s.before.keys().contains("new") and at(s.before, "new").created == s.cutoff))
  val lookupExact = s.op != "lookup" or ((s.result == "ack") ==
    (s.receipts.keys().contains("new") and s.retryForce == s.force)) and
    ((s.result == "not_found") == not(s.receipts.keys().contains("new")))
  val safety = exactLease and guardedForce and checkedStructure and originalETag and atomicFailure and
    newReceiptRetained and ttlExact and publishTTL and ageExact and exactToken and lookupExact
  val forcedNonFF = s.committed and s.force and not(s.ff)
  val expiredUnknown = s.lost and s.result == "not_found" and not(s.receipts.keys().contains("new"))
  val recoveredUnknown = s.lost and s.result == "ack"
  val strictTTLBoundary = s.op == "publish" and s.committed and s.ttl == 10 and s.receipts.keys().contains("old")
  action badTimestampMatched = s' = { ...s, op: "lookup", result: "invalid_state", retryForce: s.force,
    retryStamp: 19, receipts: Map("new" -> intent(s.force, s.isTag, s.expected)) }
  action badStaleLease = s' = { ...s, committed: true, isTag: false, expected: 2, oldHead: 1 }
  action badBlindForce = s' = { ...s, committed: true, force: true, expected: 0 }
  action badTagForce = s' = { ...s, committed: true, force: true, isTag: true }
  action badDamagedForce = s' = { ...s, committed: true, damaged: true, isTag: false }
  action badLostETag = s' = { ...s, committed: true, cas: true, revision: 1, captured: 0 }
  action badForceAlias = s' = { ...s, op: "lookup", result: "ack", retryForce: not(s.force) }
  action badExpiredAck = s' = { ...s, op: "lookup", result: "ack", receipts: Map() }
  action badTokenTimeIgnored = s' = { ...s, op: "delete", before: Map("new" -> old), cutoff: 20, deleted: true }
  action badAgeBoundary = s' = { ...s, op: "prune", before: Map("old" -> old), cutoff: 10, receipts: Map("old" -> old) }
  action badDefaultExpiry = s' = { ...s, op: "gc", ttl: 0, before: Map("old" -> old), receipts: Map() }
  action badTTLBoundary = s' = { ...s, op: "gc", now: 20, ttl: 10, before: Map("old" -> old), receipts: Map() }
  action badNewReceiptExpiry = s' = { ...s, op: "publish", committed: true, receipts: Map("new" -> old) }
}
