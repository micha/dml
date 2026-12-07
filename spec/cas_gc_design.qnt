// Slice D2 MODEL FIRST: three closures, seven immutable keys, two heads,
// one retained historical receipt, one metadata publisher/head updater/deleter,
// one receipt pruner, one inspection and one explicit collection. Closures A/B
// share piece 3; orphan C can be an in-flight publisher's staged closure.
// Objects 1/2/6 abstract manifests, 3/4/5/7 typed pieces. Strong ETags and
// validated SHA-256/length observations are assumed; token abstracts exact
// target + ETag + metadata bytes + complete ordered namespace including sizes.
// Full closure validation and pagination checks precede any delete. Metadata
// changes may race before/between inspection, arming and the first deletion.
// AFTER the final pre-delete check truthful operator quiescence excludes writers/readers:
// ETag checks alone cannot close a check/delete race or protect staged uploads.
// One-key deletes are acknowledged individually; interruption can leave an
// arbitrary acknowledged subset plus an unknown final deletion. Reinspection
// observes the remainder. No locking, generations/ABA, S3 old-version purge,
// hostile concurrent mutation, crash durability or liveness claim is made.
module cas_gc_design {
  pure val universe = Set(1, 2, 3, 4, 5, 6, 7)
  pure def closure(root: int): Set[int] =
    if (root == 1) Set(1, 3, 4) else if (root == 2) Set(2, 3, 5) else Set(6, 7)
  pure def reach(heads: Set[int], receipts: Set[int]): Set[int] =
    heads.union(receipts).fold(Set(), (out, root) => out.union(closure(root)))
  type State = { phase: str, initialized: bool, foreign: bool, complete: bool,
    heads: Set[int], receipts: Set[int], revision: int, objects: Set[int], bad: Set[int],
    capturedRevision: int, capturedObjects: Set[int], protected: Set[int],
    garbage: Set[int], token: bool, expected: bool, quiescent: bool,
    publisher: bool, pruner: bool, damaged: bool, started: bool, frozen: bool, pending: int,
    removed: Set[int], acknowledged: Set[int], result: str, reinspected: bool,
    remaining: Set[int], op: str, beforeObjects: Set[int], beforeRevision: int }
  var s: State
  action init = s' = { phase: "start", initialized: true, foreign: false, complete: true,
    heads: Set(1), receipts: Set(2), revision: 0, objects: universe, bad: Set(),
    capturedRevision: 0, capturedObjects: Set(), protected: Set(), garbage: Set(),
    token: false, expected: false, quiescent: false, publisher: false, pruner: false,
    damaged: false, started: false, frozen: false, pending: 0, removed: Set(), acknowledged: Set(),
    result: "none", reinspected: false, remaining: Set(), op: "init",
    beforeObjects: universe, beforeRevision: 0 }
  action absent = all { s.phase == "start", s.initialized,
    s' = { ...s, initialized: false, op: "absent" } }
  action foreign = all { s.phase == "start", not(s.foreign),
    s' = { ...s, foreign: true, op: "foreign" } }
  action damage(key: int, corrupt: bool): bool = all {
    s.phase == "start", not(s.damaged),
    s' = { ...s, damaged: true, op: "damage",
      objects: if (corrupt) s.objects else s.objects.exclude(Set(key)),
      bad: if (corrupt) Set(key) else Set() }
  }
  action inspect(complete: bool): bool = {
    val protected = reach(s.heads, s.receipts)
    val valid = s.initialized and not(s.foreign) and complete and
      protected.subseteq(s.objects) and protected.intersect(s.bad) == Set()
    all { s.phase == "start",
      s' = { ...s, phase: "inspected", complete: complete, protected: protected,
        capturedRevision: s.revision, capturedObjects: s.objects,
        garbage: s.objects.exclude(protected), token: valid, op: "inspect" }
    }
  }
  action collect(quiescent: bool, expected: bool): bool = {
    val accepted = s.token and expected and quiescent and
      s.revision == s.capturedRevision and s.objects == s.capturedObjects
    all { s.phase == "inspected",
      s' = { ...s, phase: if (accepted) "armed" else "done", expected: expected,
        quiescent: quiescent, op: "collect",
        result: if (accepted) "none" else "rejected" }
    }
  }
  action publisher(operation: str): bool = all {
    not(s.publisher), not(s.frozen),
    s' = { ...s, publisher: true, revision: s.revision + 1, op: "publisher",
      heads: if (operation == "delete") Set() else if (operation == "update") Set(3)
        else s.heads.union(Set(3)) }
  }
  action prune = all {
    not(s.pruner), not(s.frozen),
    s' = { ...s, pruner: true, receipts: Set(), revision: s.revision + 1, op: "prune" }
  }
  action check(key: int): bool = {
    val stable = s.revision == s.capturedRevision
    all { s.phase == "armed", s.garbage.contains(key), s.objects.contains(key),
      s' = { ...s, phase: if (stable) "deleting" else "done", op: "check",
        pending: if (stable) key else 0, frozen: s.frozen or (stable and s.quiescent),
        result: if (stable) "none" else "conflict" }
    }
  }
  action delete = all {
    s.phase == "deleting",
    s' = { ...s, phase: "armed", op: "delete", started: true,
      beforeObjects: s.objects, beforeRevision: s.revision,
      objects: s.objects.exclude(Set(s.pending)), bad: s.bad.exclude(Set(s.pending)),
      removed: s.removed.union(Set(s.pending)),
      acknowledged: s.acknowledged.union(Set(s.pending)), pending: 0 }
  }
  action finish = all {
    s.phase == "armed", s.garbage.intersect(s.objects) == Set(),
    s' = { ...s, phase: "done", result: "ok", op: "finish" }
  }
  action interrupt(committed: bool): bool = all {
    s.phase == "deleting",
    s' = { ...s, phase: "done", result: "outcome_unknown", started: true,
      op: "interrupt", beforeObjects: s.objects, beforeRevision: s.revision,
      objects: if (committed) s.objects.exclude(Set(s.pending)) else s.objects,
      bad: if (committed) s.bad.exclude(Set(s.pending)) else s.bad,
      removed: if (committed) s.removed.union(Set(s.pending)) else s.removed }
  }
  action reinspect = all {
    s.phase == "done", not(s.reinspected),
    s' = { ...s, reinspected: true, remaining: s.objects.exclude(reach(s.heads, s.receipts)),
      op: "reinspect" }
  }
  action step = any {
    absent, foreign,
    nondet key = universe.oneOf()
    nondet corrupt = Set(false, true).oneOf()
    damage(key, corrupt),
    nondet complete = Set(false, true).oneOf()
    inspect(complete),
    nondet quiescent = Set(false, true).oneOf()
    nondet expected = Set(false, true).oneOf()
    collect(quiescent, expected),
    nondet operation = Set("publish", "update", "delete").oneOf()
    publisher(operation), prune,
    nondet key = universe.oneOf()
    check(key), delete, finish,
    nondet committed = Set(false, true).oneOf()
    interrupt(committed), reinspect, s' = s,
  }
  val explicitGuards = s.removed == Set() or (s.quiescent and s.expected and s.token)
  val fullValidation = s.removed == Set() or (s.initialized and not(s.foreign) and s.complete and
    s.protected.subseteq(s.objects) and s.protected.intersect(s.bad) == Set())
  val protectedIntact = s.removed.intersect(s.protected) == Set()
  val currentPinsPreserved = s.removed.intersect(reach(s.heads, s.receipts)) == Set()
  val exactCandidates = s.removed.subseteq(s.garbage)
  val originalETag = not(Set("delete", "interrupt").contains(s.op)) or
    s.objects == s.beforeObjects or s.beforeRevision == s.capturedRevision
  val acknowledgedOnly = s.acknowledged.subseteq(s.removed)
  val honestSuccess = s.result != "ok" or s.garbage.intersect(s.objects) == Set()
  val exactReinspection = s.op != "reinspect" or s.remaining == s.objects.exclude(reach(s.heads, s.receipts))
  invariant safety = explicitGuards and fullValidation and protectedIntact and
    currentPinsPreserved and exactCandidates and originalETag and acknowledgedOnly and
    honestSuccess and exactReinspection
  observation collected = s.result == "ok" and s.removed == Set(6, 7)
  observation receiptOnlyProtected = s.result == "ok" and s.objects.contains(2) and s.objects.contains(5)
  observation sharedPieceProtected = s.result == "ok" and s.objects.contains(3)
  observation receiptReleased = s.pruner and s.result == "ok" and s.removed.contains(2)
  observation headReleased = s.publisher and s.heads == Set() and s.result == "ok" and s.removed.contains(1)
  observation headUpdated = s.publisher and s.heads == Set(3) and s.result == "ok" and s.objects.contains(6)
  observation staleETagRejected = s.result == "conflict" and s.removed == Set()
  observation noQuiescenceRejected = s.result == "rejected" and not(s.quiescent) and s.removed == Set()
  observation staleTokenRejected = s.result == "rejected" and not(s.expected) and s.removed == Set()
  observation foreignRejected = s.foreign and s.result == "rejected" and s.removed == Set()
  observation absentRejected = not(s.initialized) and s.result == "rejected" and s.removed == Set()
  observation damageRejected = s.damaged and not(s.token) and s.result == "rejected"
  observation partialSweep = s.result == "outcome_unknown" and s.acknowledged.size() == 1
  observation lostDeleteAcknowledgement = s.result == "outcome_unknown" and s.removed != s.acknowledged
  observation freshRemainder = s.reinspected and s.result == "outcome_unknown" and s.remaining.size() == 1

  // Run each independently with --step=bad*. Each must find a counterexample.
  action badNoQuiescence = s' = { ...s, removed: Set(6), quiescent: false }
  action badToken = s' = { ...s, removed: Set(6), quiescent: true, expected: false }
  action badForeign = s' = { ...s, removed: Set(6), quiescent: true, expected: true,
    token: true, foreign: true }
  action badAbsent = s' = { ...s, removed: Set(6), quiescent: true, expected: true,
    token: true, initialized: false }
  action badIncomplete = s' = { ...s, removed: Set(6), quiescent: true, expected: true,
    token: true, complete: false }
  action badLivePin = s' = { ...s, removed: Set(1), protected: Set(1), quiescent: true,
    expected: true, token: true, garbage: Set(1) }
  action badReceiptPin = s' = { ...s, removed: Set(2), protected: Set(2), quiescent: true,
    expected: true, token: true, garbage: Set(2) }
  action badETag = s' = { ...s, op: "delete", beforeRevision: 1, capturedRevision: 0,
    beforeObjects: universe, objects: universe.exclude(Set(6)) }
  action badConcurrentPublish = s' = { ...s, heads: Set(3), removed: Set(6),
    protected: Set(1, 2, 3, 4, 5), garbage: Set(6, 7), quiescent: true,
    expected: true, token: true }
  action badPartialSuccess = s' = { ...s, result: "ok", garbage: Set(6, 7), objects: Set(7) }
  action badDamagedPin = s' = { ...s, removed: Set(6), quiescent: true, expected: true,
    token: true, garbage: Set(6), protected: Set(1), bad: Set(1) }

  // Mechanistic controls: actual inspect/check/publish/delete histories, rather
  // than fabricated final states. Check currentPinsPreserved for badRaceStep,
  // and originalETag for badETagStep. The former publishes staged closure C in
  // the unavoidable check/delete gap when operator quiescence is omitted.
  action unsafeCollect = all { s.phase == "inspected", s.token,
    s' = { ...s, phase: "armed", expected: true, quiescent: false, op: "collect" } }
  action unsafeCheck = all { s.phase == "armed", s.garbage.contains(6),
    s' = { ...s, phase: "deleting", pending: 6, frozen: true, op: "check" } }
  action badRaceStep = any { inspect(true), unsafeCollect, check(6),
    publisher("publish"), delete, s' = s }
  action badETagStep = any { inspect(true), collect(true, true),
    publisher("publish"), unsafeCheck, delete, s' = s }
}

