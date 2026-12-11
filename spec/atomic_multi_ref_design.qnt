// M3 PREIMPLEMENTATION DESIGN. Finite: five mixed updates (normal head put,
// forced head put, head delete, tag create, tag delete), one unrelated ref,
// two tips, one competing metadata revision, one receipt and two tracking refs.
// Canonical descriptor hashing is abstracted as exact order-independent intent;
// SHA256 collision resistance and complete native/CAS all-parent closure checks
// are assumptions. A normal head's ancestry is checked under its OWN target,
// not under a sibling stream root. Native writes are one LMDB transaction; CAS
// publication is one original-ETag conditional metadata write after ALL-root
// preflight. Immutable staging may survive rejection; refs/receipts may not.
// No unbounded concurrency, wall-clock/liveness, crash/ABA or codec proof.
module atomic_multi_ref_design {
  type State = { checked: bool, actual: List[int], wanted: List[int],
    actualReceipt: int, wantedReceipt: int, actualOk: bool, wantedOk: bool,
    actualStage: bool, wantedStage: bool, writes: int, wantedWrites: int,
    actualTracking: List[int], wantedTracking: List[int],
    actualResult: str, wantedResult: str, attempts: int, wantedAttempts: int }
  var s: State
  pure val before = List(1, 1, 1, 0, 1, 1)
  pure val after = List(2, 2, 0, 2, 0, 1)
  action init = s' = { checked: false, actual: before, wanted: before,
    actualReceipt: 0, wantedReceipt: 0, actualOk: false, wantedOk: false,
    actualStage: false, wantedStage: false, writes: 0, wantedWrites: 0,
    actualTracking: List(1, 0), wantedTracking: List(1, 0),
    actualResult: "none", wantedResult: "none", attempts: 0, wantedAttempts: 0 }

  action publication(partial: bool, duplicateBypass: bool, tagForce: bool,
      unionAncestry: bool, lostETag: bool, perRefCAS: bool,
      earlyStage: bool, dropReceipt: bool): bool = {
    nondet conflict = Set(false, true).oneOf()
    nondet duplicate = Set(false, true).oneOf()
    nondet forceTag = Set(false, true).oneOf()
    nondet ownAncestor = Set(false, true).oneOf()
    nondet siblingAncestor = Set(false, true).oneOf()
    nondet damaged = Set(false, true).oneOf()
    nondet allRootsValid = Set(false, true).oneOf()
    nondet race = Set(false, true).oneOf()
    nondet cas = Set(false, true).oneOf()
    val guard = not(conflict) and not(duplicate) and not(forceTag) and
      ownAncestor and not(damaged)
    val actualGuard = (not(conflict) or partial) and
      (not(duplicate) or duplicateBypass) and (not(forceTag) or tagForce) and
      (ownAncestor or (unionAncestry and siblingAncestor)) and not(damaged)
    val staged = guard and allRootsValid
    val actualStaged = actualGuard and (allRootsValid or earlyStage)
    val committed = staged and (not(cas) or not(race))
    val actualCommitted = actualStaged and allRootsValid and
      (not(cas) or not(race) or lostETag)
    all { not(s.checked),
      s' = { ...s, checked: true,
        wanted: if (committed) after else before,
        actual: if (partial and conflict and actualCommitted) before.replaceAt(0, 2)
          else if (actualCommitted) after else before,
        wantedReceipt: if (committed) 1 else 0,
        actualReceipt: if (actualCommitted and not(dropReceipt)) 1 else 0,
        wantedOk: committed, actualOk: actualCommitted,
        wantedStage: staged, actualStage: actualStaged,
        wantedWrites: if (committed) 1 else 0,
        writes: if (actualCommitted) (if (cas and perRefCAS) 5 else 1) else 0 } }
  }

  action recovery(aliasIntent: bool, retryUnknown: bool, expireLookup: bool,
      timestampIdentity: bool): bool = {
    nondet retained = Set(false, true).oneOf()
    nondet exactDescriptors = Set(false, true).oneOf()
    nondet exactStream = Set(false, true).oneOf()
    nondet exactKindOp = Set(false, true).oneOf()
    nondet differentTime = Set(false, true).oneOf()
    val exact = exactDescriptors and exactStream and exactKindOp
    val actualExact = (exact or aliasIntent) and
      (not(timestampIdentity) or not(differentTime))
    val found = retained and not(expireLookup)
    val expectedResult = if (not(retained)) "not_found" else
      if (exact) "ack" else "invalid_state"
    val actualResult = if (not(found)) "not_found" else
      if (actualExact) "ack" else "invalid_state"
    all { not(s.checked),
      s' = { ...s, checked: true,
        wantedResult: expectedResult, actualResult: actualResult,
        wantedAttempts: 1, attempts: if (retryUnknown and not(found)) 2 else 1,
        // A lookup never mutates metadata, even with TTL configured.
        wantedReceipt: if (retained) 1 else 0,
        actualReceipt: if (found) 1 else 0 } }
  }

  action tracking(partial: bool, lostDefinition: bool, skipTagGuard: bool,
      repairDamage: bool): bool = {
    nondet definitionMatches = Set(false, true).oneOf()
    nondet headMatches = Set(false, true).oneOf()
    nondet tagMatches = Set(false, true).oneOf()
    nondet damagedOld = Set(false, true).oneOf()
    nondet allRootsValid = Set(false, true).oneOf()
    val allowed = definitionMatches and headMatches and tagMatches and
      not(damagedOld) and allRootsValid
    val actualAllowed = (definitionMatches or lostDefinition) and headMatches and
      (tagMatches or skipTagGuard) and (not(damagedOld) or repairDamage) and allRootsValid
    val actualRefs = if (actualAllowed) List(2, 2) else
      if (partial and headMatches and not(tagMatches)) List(2, 0) else List(1, 0)
    all { not(s.checked),
      s' = { ...s, checked: true,
        wantedTracking: if (allowed) List(2, 2) else List(1, 0),
        actualTracking: actualRefs, wantedOk: allowed, actualOk: actualAllowed } }
  }

  // Expiry and batch publication are a single rollback unit; the new receipt
  // is exempt. Explicit age prune uses <=, opt-in automatic TTL uses strict <,
  // and now<=ttl never subtracts/underflows. Reordering descriptors is identity.
  action receipts(nonAtomic: bool, ageStrict: bool, ttlInclusive: bool,
      underflow: bool, pruneNew: bool, orderedIdentity: bool): bool = {
    nondet now = Set(5, 10, 20, 21).oneOf()
    nondet ttl = Set(0, 10).oneOf()
    nondet cutoff = Set(9, 10).oneOf()
    nondet accepted = Set(false, true).oneOf()
    nondet reordered = Set(false, true).oneOf()
    val expires = ttl > 0 and now > ttl and 10 < now - ttl
    val actualExpires = ttl > 0 and ((now > ttl and
      (10 < now - ttl or (ttlInclusive and 10 == now - ttl))) or
      (underflow and now < ttl))
    val oldKept = not(accepted and expires)
    val actualOldKept = not((accepted or nonAtomic) and actualExpires)
    val ageKept = 10 > cutoff
    val actualAgeKept = if (ageStrict) 10 >= cutoff else 10 > cutoff
    all { not(s.checked),
      s' = { ...s, checked: true,
        wanted: List(if (oldKept) 1 else 0, if (ageKept) 1 else 0,
          if (accepted) 1 else 0),
        actual: List(if (actualOldKept) 1 else 0, if (actualAgeKept) 1 else 0,
          if (accepted and not(pruneNew)) 1 else 0),
        wantedResult: "ack",
        actualResult: if (reordered and orderedIdentity) "invalid_state" else "ack" } }
  }

  // Capability negotiation precedes capture/staging. A successful publish RPC
  // is not a confirmed ACK until clean transport close; no local tracking write
  // is permitted after a lost reply/close, even if the remote committed.
  action lifecycle(skipCapability: bool, ignoreClose: bool, partialAck: bool): bool = {
    nondet supported = Set(false, true).oneOf()
    nondet published = Set(false, true).oneOf()
    nondet reply = Set(false, true).oneOf()
    nondet closed = Set(false, true).oneOf()
    val confirmed = supported and published and reply and closed
    val actualConfirmed = (supported or skipCapability) and published and reply and
      (closed or ignoreClose)
    all { not(s.checked),
      s' = { ...s, checked: true,
        wantedStage: supported, actualStage: supported or skipCapability,
        wantedTracking: if (confirmed) List(2, 2) else List(1, 0),
        actualTracking: if (actualConfirmed) List(2, if (partialAck) 0 else 2)
          else List(1, 0) } }
  }

  action step = any {
    publication(false, false, false, false, false, false, false, false),
    recovery(false, false, false, false),
    tracking(false, false, false, false),
    receipts(false, false, false, false, false, false),
    lifecycle(false, false, false),
    s' = s
  }
  val safety = s.actual == s.wanted and s.actualReceipt == s.wantedReceipt and
    s.actualOk == s.wantedOk and s.actualStage == s.wantedStage and
    s.writes == s.wantedWrites and s.actualTracking == s.wantedTracking and
    s.actualResult == s.wantedResult and s.attempts == s.wantedAttempts
  action badPartialBatch = publication(true, false, false, false, false, false, false, false)
  action badDuplicateRef = publication(false, true, false, false, false, false, false, false)
  action badTagForce = publication(false, false, true, false, false, false, false, false)
  action badCrossRootAncestry = publication(false, false, false, true, false, false, false, false)
  action badLostETag = publication(false, false, false, false, true, false, false, false)
  action badPerRefCAS = publication(false, false, false, false, false, true, false, false)
  action badStageBeforeAllRoots = publication(false, false, false, false, false, false, true, false)
  action badMissingReceipt = publication(false, false, false, false, false, false, false, true)
  action badIntentAlias = recovery(true, false, false, false)
  action badRetryUnknown = recovery(false, true, false, false)
  action badLookupExpiry = recovery(false, false, true, false)
  action badTimestampIdentity = recovery(false, false, false, true)
  action badPartialTracking = tracking(true, false, false, false)
  action badChangedDefinition = tracking(false, true, false, false)
  action badMissingTagCAS = tracking(false, false, true, false)
  action badTrackingRepair = tracking(false, false, false, true)
  action badPruneOnFailure = receipts(true, false, false, false, false, false)
  action badAgeBoundary = receipts(false, true, false, false, false, false)
  action badTTLBoundary = receipts(false, false, true, false, false, false)
  action badTTLUnderflow = receipts(false, false, false, true, false, false)
  action badPruneNew = receipts(false, false, false, false, true, false)
  action badOrderedIdentity = receipts(false, false, false, false, false, true)
  action badMissingCapability = lifecycle(true, false, false)
  action badACKBeforeClose = lifecycle(false, true, false)
  action badPartialACKTracking = lifecycle(false, false, true)
}
