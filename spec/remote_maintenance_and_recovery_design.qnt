// M4 PREIMPLEMENTATION DESIGN. Finite: three commits, one live head, one live
// tag, a saved single root or two DISTINCT batch roots, one staging inventory,
// two token generations, and one GC transaction. Tip 2 has ancestor 1; tip 3
// is unrelated. Head advance, force-push and deletion are represented by the
// live tips chosen at recovery time. Reachability for ALL saved roots and exact
// reconstruction use ONE read snapshot; SHA256 collision resistance, native
// integrity/reachability traversal and atomic LMDB transactions are assumptions.
// Native DMLP v1 receipts retain NO objects; CAS receipts retain ALL put-root closures.
// Cleanup quiescence is an external assertion, not a lock. A partial filesystem
// deletion changes the exact token and requires inspection before retry. No
// liveness, unbounded concurrency, codec, filesystem containment or crash proof.
module remote_maintenance_and_recovery_design {
  type State = { checked: bool, actual: str, wanted: str,
    actualObjects: Set[int], wantedObjects: Set[int],
    actualTracking: Set[int], wantedTracking: Set[int],
    actualStages: Set[int], wantedStages: Set[int],
    actualRemoved: int, wantedRemoved: int, actualReads: int, wantedReads: int }
  var s: State
  pure val objects = Set(1, 2, 3)
  action init = s' = { checked: false, actual: "none", wanted: "none",
    actualObjects: objects, wantedObjects: objects,
    actualTracking: Set(), wantedTracking: Set(),
    actualStages: Set(1, 2), wantedStages: Set(1, 2),
    actualRemoved: 0, wantedRemoved: 0, actualReads: 0, wantedReads: 0 }
  pure def closure(tip: int): Set[int] =
    if (tip == 2) Set(1, 2) else if (tip == 0) Set() else Set(tip)

  action recovery(skipCapability: bool, anyRoot: bool, arbitraryRoot: bool,
      ignoreDigest: bool, advanceRejected: bool, splitSnapshot: bool): bool = {
    nondet headTip = Set(0, 1, 2, 3).oneOf()
    nondet tag = Set(0, 1, 3).oneOf()
    nondet batch = Set(false, true).oneOf()
    nondet supported = Set(false, true).oneOf()
    nondet exactStream = Set(false, true).oneOf()
    nondet exactManifest = Set(false, true).oneOf()
    val roots = if (batch) Set(1, 3) else Set(1)
    val live = closure(headTip).union(closure(tag))
    val reachable = roots.subseteq(live)
    val actualReachable = reachable or arbitraryRoot or
      (anyRoot and roots.intersect(live) != Set())
    val exact = exactStream and exactManifest
    val result = if (not(supported)) "unsupported_profile" else
      if (not(reachable)) "not_found" else if (not(exact)) "invalid_state" else "ok"
    val observed = if (not(supported) and not(skipCapability)) "unsupported_profile" else
      if (not(actualReachable)) "not_found" else
      if (not(exact) and not(ignoreDigest)) "invalid_state" else "ok"
    all { not(s.checked), s' = { ...s, checked: true, actual: observed, wanted: result,
      wantedTracking: if (result == "ok") roots else Set(),
      actualTracking: if (observed == "ok" or advanceRejected) roots else Set(),
      wantedReads: if (supported) 1 else 0,
      actualReads: if (supported or skipCapability)
        (if (batch and splitSnapshot) 2 else 1) else 0 } }
  }

  action gc(skipPrivilege: bool, ignoreDamage: bool, partial: bool,
      nativeReceiptPins: bool, loseCASRoot: bool): bool = {
    nondet allowed = Set(false, true).oneOf()
    nondet damaged = Set(false, true).oneOf()
    nondet fails = Set(false, true).oneOf()
    nondet cas = Set(false, true).oneOf()
    // Head 2 pins {1,2}; a batch receipt's put roots {1,3} pin ALL their
    // closures on CAS only, even when root 3 is absent from every live ref.
    val protected = closure(2).union(if (cas) Set(1, 3) else Set())
    val actualProtected = closure(2).union(
      if ((cas and not(loseCASRoot)) or (not(cas) and nativeReceiptPins)) Set(1, 3)
      else Set())
    val result = if (not(allowed)) "unsupported_profile" else
      if (damaged) "integrity_error" else if (fails) "storage_error" else "ok"
    val observed = if (not(allowed) and not(skipPrivilege)) "unsupported_profile" else
      if (damaged and not(ignoreDamage)) "integrity_error" else
      if (fails) "storage_error" else "ok"
    val swept = if (result == "ok") protected else objects
    val actualSwept = if (observed == "ok") actualProtected else
      if (partial and fails and allowed and not(damaged)) Set(1, 2) else objects
    all { not(s.checked), s' = { ...s, checked: true, actual: observed, wanted: result,
      wantedObjects: swept, actualObjects: actualSwept,
      wantedRemoved: objects.size() - swept.size(),
      actualRemoved: objects.size() - actualSwept.size() } }
  }

  action cleanup(skipPrivilege: bool, skipExpected: bool, skipQuiescent: bool,
      retryPartial: bool): bool = {
    nondet allowed = Set(false, true).oneOf()
    nondet exact = Set(false, true).oneOf()
    nondet quiescent = Set(false, true).oneOf()
    nondet partial = Set(false, true).oneOf()
    nondet reinspected = Set(false, true).oneOf()
    val permitted = allowed and exact and quiescent
    val actualPermitted = (allowed or skipPrivilege) and (exact or skipExpected) and
      (quiescent or skipQuiescent)
    // If partial, stage 1 is gone before failure. Retrying the OLD inspected
    // token cannot delete stage 2; only a fresh inspection authorizes retry.
    val kept = if (not(permitted)) Set(1, 2) else
      if (partial and not(reinspected)) Set(2) else Set()
    val actualKept = if (not(actualPermitted)) Set(1, 2) else
      if (partial and not(reinspected) and not(retryPartial)) Set(2) else Set()
    val result = if (not(allowed)) "unsupported_profile" else
      if (not(quiescent)) "invalid_argument" else if (not(exact)) "invalid_state" else
      if (partial and not(reinspected)) "reinspect" else "ok"
    val observed = if (not(allowed) and not(skipPrivilege)) "unsupported_profile" else
      if (not(quiescent) and not(skipQuiescent)) "invalid_argument" else
      if (not(exact) and not(skipExpected)) "invalid_state" else
      if (partial and not(reinspected) and not(retryPartial)) "reinspect" else "ok"
    all { not(s.checked), s' = { ...s, checked: true, actual: observed, wanted: result,
      wantedStages: kept, actualStages: actualKept } }
  }

  // A native mutation is ambiguous from its first byte through clean close.
  // Neither framed success nor framed rejection allows retry after lost close.
  action transport(ignoreClose: bool, retryMutation: bool, earlyTracking: bool): bool = {
    nondet mutation = Set(false, true).oneOf()
    nondet reply = Set(false, true).oneOf()
    nondet closed = Set(false, true).oneOf()
    val confirmed = reply and closed
    val result = if (confirmed) "ok" else
      if (mutation) "outcome_unknown" else "transport_error"
    val observed = if (reply and (closed or ignoreClose)) "ok" else
      if (mutation) "outcome_unknown" else "transport_error"
    all { not(s.checked), s' = { ...s, checked: true, actual: observed, wanted: result,
      wantedReads: 1, actualReads: if (mutation and not(confirmed) and retryMutation) 2 else 1,
      wantedTracking: if (not(mutation) and confirmed) Set(1) else Set(),
      actualTracking: if (not(mutation) and (confirmed or (reply and earlyTracking))) Set(1) else Set() } }
  }
  action step = any { recovery(false, false, false, false, false, false),
    gc(false, false, false, false, false), cleanup(false, false, false, false),
    transport(false, false, false), s' = s }
  val safety = s.actual == s.wanted and s.actualObjects == s.wantedObjects and
    s.actualTracking == s.wantedTracking and s.actualStages == s.wantedStages and
    s.actualRemoved == s.wantedRemoved and s.actualReads == s.wantedReads
  action badMissingRecoveryCapability = recovery(true, false, false, false, false, false)
  action badAnyBatchRoot = recovery(false, true, false, false, false, false)
  action badUnreachableRoot = recovery(false, false, true, false, false, false)
  action badSavedDigest = recovery(false, false, false, true, false, false)
  action badRejectedTracking = recovery(false, false, false, false, true, false)
  action badSplitReadSnapshot = recovery(false, false, false, false, false, true)
  action badGCPrivilege = gc(true, false, false, false, false)
  action badIntegrityBypass = gc(false, true, false, false, false)
  action badPartialNativeCollection = gc(false, false, true, false, false)
  action badNativeReceiptRetention = gc(false, false, false, true, false)
  action badLostCASBatchRoot = gc(false, false, false, false, true)
  action badStagingPrivilege = cleanup(true, false, false, false)
  action badStaleInspection = cleanup(false, true, false, false)
  action badNotQuiescent = cleanup(false, false, true, false)
  action badRetryWithoutReinspection = cleanup(false, false, false, true)
  action badIgnoreTransportClose = transport(true, false, false)
  action badRetryUnknownMutation = transport(false, true, false)
  action badTrackBeforeCleanClose = transport(false, false, true)
}
